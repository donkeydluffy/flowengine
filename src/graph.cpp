#include "flowengine/graph.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/device_backend.h"
#include "flowengine/memory_transfer.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"

#include "internal/config_resolve.h"
#include "internal/graph_data.h"
#include "internal/identifiers.h"
#include "internal/input_group_config.h"
#include "internal/memory_transfer.h"

namespace fe {
namespace {

std::uint64_t next_revision() noexcept {
  static std::atomic<std::uint64_t> counter{1};
  return counter.fetch_add(1, std::memory_order_relaxed);
}

bool is_dropping(QueueFullPolicy policy) noexcept {
  switch (policy) {
    case QueueFullPolicy::DropOldest:
    case QueueFullPolicy::DropNewest:
    case QueueFullPolicy::LatestOnly:
    case QueueFullPolicy::Sample:
    case QueueFullPolicy::Coalesce:
      return true;
    case QueueFullPolicy::Block:
    case QueueFullPolicy::SpillToDisk:
    case QueueFullPolicy::Fail:
      return false;
  }
  return false;
}

bool must_not_drop(TrafficClass traffic_class) noexcept {
  return traffic_class == TrafficClass::Control || traffic_class == TrafficClass::State;
}

Status validate_edge_options(const EdgeOptions& options, TrafficClass from_class,
                             TrafficClass to_class, MemoryDomain memory_domain) {
  if (options.policy == QueueFullPolicy::SpillToDisk && memory_domain != MemoryDomain::HostHeap) {
    return invalid_argument_error("SpillToDisk requires HostHeap payloads (port memory domain is " +
                                  std::string(memory_domain_name(memory_domain)) + ")");
  }
  if (options.max_packets == 0) {
    return invalid_argument_error(
        "max_packets must be >= 1 (zero-capacity edges are not supported)");
  }
  if (options.max_bytes == 0) {
    return invalid_argument_error("max_bytes must be >= 1");
  }
  if (options.max_staged_packets == 0) {
    return invalid_argument_error("max_staged_packets must be >= 1");
  }
  if (options.latency_budget_ns < 0) {
    return invalid_argument_error("latency_budget_ns must not be negative");
  }
  if (options.policy == QueueFullPolicy::Sample && options.sample_every == 0) {
    return invalid_argument_error("sample_every must be >= 1");
  }
  if (options.policy == QueueFullPolicy::SpillToDisk &&
      (options.spill.max_packets == 0 || options.spill.max_bytes == 0)) {
    return invalid_argument_error("spill.max_packets and spill.max_bytes must be >= 1");
  }
  if (is_dropping(options.policy) && (must_not_drop(from_class) || must_not_drop(to_class))) {
    return invalid_argument_error("policy " + std::string(queue_full_policy_name(options.policy)) +
                                  " may drop packets, which Control/State ports forbid");
  }
  return {};
}

std::string type_text(const PortDescriptor& port) {
  std::string text = "'" + port.data_type + "'";
  if (port.schema_id != 0) {
    text += " (schema " + std::to_string(port.schema_id) + " v" +
            std::to_string(port.schema_version) + ")";
  }
  return text;
}

// Data types and schemas (memory domains are checked by the caller).
Result<SchemaMatch> check_compatible(const PortDescriptor& out, const PortDescriptor& in,
                                     const SchemaRegistry& schemas) {
  const bool any = out.data_type == kAnyDataType || in.data_type == kAnyDataType;
  if (!any && out.data_type != in.data_type) {
    return invalid_argument_error("output type " + type_text(out) +
                                  " is not compatible with input type " + type_text(in));
  }
  Result<SchemaMatch> match = schemas.match(out, in);
  if (!match.ok()) {
    return invalid_argument_error("output schema " + type_text(out) +
                                  " does not match input schema " + type_text(in) + ": " +
                                  match.status().message());
  }
  return match;
}

// Ports of different memory domains with no converter registered for the pair.
Status domain_error(const PortDescriptor& out, const PortDescriptor& in) {
  return invalid_argument_error(
      "memory domains differ (" + std::string(memory_domain_name(out.memory_domain)) + " -> " +
      std::string(memory_domain_name(in.memory_domain)) + "); insert an explicit transfer node");
}

// A port in the GpuDevice domain while no DeviceBackend is registered: nothing could allocate
// or convert its payloads.
Status device_port_error(const NodeDescriptor& descriptor) {
  const auto device = [](const PortDescriptor& port) {
    return port.memory_domain == MemoryDomain::GpuDevice;
  };
  const auto in = std::find_if(descriptor.inputs.begin(), descriptor.inputs.end(), device);
  const auto out = std::find_if(descriptor.outputs.begin(), descriptor.outputs.end(), device);
  if ((in == descriptor.inputs.end() && out == descriptor.outputs.end()) ||
      registered_device_backend() != nullptr) {
    return {};
  }
  const bool input = in != descriptor.inputs.end();
  return failed_precondition_error((input ? "input port '" + in->id : "output port '" + out->id) +
                                   "' is in memory domain GpuDevice, which needs a registered "
                                   "DeviceBackend (none is registered)");
}

// A graph input or output on a GpuDevice port: packets crossing the graph boundary are host
// packets (callers, replay digests and comparisons read their bytes).
Status device_binding_error(const PortDescriptor& port) {
  if (port.memory_domain != MemoryDomain::GpuDevice) {
    return {};
  }
  return invalid_argument_error("port '" + port.id +
                                "' is in memory domain GpuDevice; graph inputs and outputs carry "
                                "host payloads (bind a port on the host side of a transfer)");
}

// A Deadline Hint set per graph (NodeOptions::deadline); the type's own was validated when
// it was registered.
Status validate_deadline_override(const NodeOptions& options, const NodeDescriptor& descriptor) {
  if (!options.deadline.has_value()) {
    return {};
  }
  const DeadlineHint& hint = *options.deadline;
  if (hint.on_miss > DeadlineMissPolicy::Fail) {
    return invalid_argument_error("unknown deadline miss policy");
  }
  if (hint.budget_ns < 0) {
    return invalid_argument_error("the deadline budget must not be negative");
  }
  if (hint.on_miss == DeadlineMissPolicy::Drop && descriptor.inputs.empty()) {
    return invalid_argument_error("deadline miss policy Drop needs input ports");
  }
  return {};
}

Status prefixed(const Status& status, const std::string& prefix) {
  return {status.code(), prefix + status.message()};
}

// The descriptor and factory of a registered type.
Status resolve_registered(const NodeRegistry& registry, const std::string& type_id,
                          NodeDescriptor& descriptor, NodeFactory& factory) {
  Result<NodeDescriptor> found = registry.descriptor(type_id);
  Result<NodeFactory> registered = registry.factory(type_id);
  if (!found.ok() || !registered.ok()) {
    return found.ok() ? registered.status() : found.status();
  }
  descriptor = std::move(found).value();
  factory = std::move(registered).value();
  return {};
}

// A built-in fe.transfer node: the graph's values of `from` and `to` set its port domains,
// and the pair needs a converter. `check` is set to the failed check.
Status resolve_transfer(const ParamSet& graph_values, NodeDescriptor& descriptor,
                        NodeFactory& factory, GraphCheck& check) {
  check = GraphCheck::Params;
  FE_ASSIGN_OR_RETURN(descriptor, detail::transfer_descriptor(graph_values));
  check = GraphCheck::NodeType;
  FE_ASSIGN_OR_RETURN(std::shared_ptr<const MemoryDomainConverter> converter,
                      detail::find_converter(descriptor.inputs[0].memory_domain,
                                             descriptor.outputs[0].memory_domain));
  factory = detail::transfer_factory(std::move(converter));
  return {};
}

}  // namespace

namespace detail {

// Validation state for one GraphBuilder::build() or check() call. Problems are recorded as
// GraphIssues; record() returns whether checking goes on (check() collects every problem,
// build() stops at the first).
class Validator {
 public:
  Validator(std::string graph_name, bool collect, const SchemaRegistry& schemas)
      : prefix_("graph '" + std::move(graph_name) + "': "), collect_(collect), schemas_(&schemas) {}

  const std::string& prefix() const noexcept { return prefix_; }
  std::vector<GraphIssue>& issues() noexcept { return issues_; }

  bool record(GraphElement element, std::size_t index, GraphCheck check, Status status) {
    issues_.push_back(GraphIssue{element, index, check, std::move(status)});
    return collect_;
  }

  // A node that is not added: edges and bindings touching it are skipped.
  bool reject_node(std::string_view id, std::size_t index, GraphCheck check, Status status) {
    failed_nodes_.emplace(id);
    return record(GraphElement::Node, index, check, std::move(status));
  }

  // `index` is the node's add_node() call.
  bool add_node(GraphNode node, NodeFactory factory, std::size_t index) {
    if (!detail::is_identifier(node.id)) {
      return reject_node(node.id, index, GraphCheck::NodeId,
                         invalid_argument_error(prefix_ + "invalid node id '" + node.id + "'"));
    }
    if (find(node.id) != kMissing) {
      // Edges naming the ID resolve to the node added first.
      return record(GraphElement::Node, index, GraphCheck::NodeId,
                    {StatusCode::AlreadyExists, prefix_ + "duplicate node id '" + node.id + "'"});
    }
    const std::string where = prefix_ + "node '" + node.id + "': ";
    const LifecycleTimeouts& timeouts = node.options.lifecycle;
    if (node.options.activation_timeout_ns < 0 || timeouts.configure_ns < 0 ||
        timeouts.prepare_ns < 0 || timeouts.initialize_state_ns < 0 || timeouts.warmup_ns < 0 ||
        timeouts.start_ns < 0 || timeouts.flush_ns < 0 || timeouts.stop_ns < 0 ||
        timeouts.freeze_ns < 0) {
      return reject_node(node.id, index, GraphCheck::NodeOptions,
                         invalid_argument_error(where + "timeouts must not be negative"));
    }
    const Status deadline = validate_deadline_override(node.options, node.descriptor);
    if (!deadline.ok()) {
      return reject_node(node.id, index, GraphCheck::NodeOptions, prefixed(deadline, where));
    }
    const Status device = device_port_error(node.descriptor);
    if (!device.ok()) {
      return reject_node(node.id, index, GraphCheck::PortType, prefixed(device, where));
    }
    Result<std::vector<InputGroupSpec>> groups =
        detail::resolve_input_groups(node.descriptor, node.options);
    if (!groups.ok()) {
      return reject_node(node.id, index, GraphCheck::InputGroup, prefixed(groups.status(), where));
    }
    node.input_groups = std::move(groups).value();
    MatcherBudget demand;
    for (const InputGroupSpec& spec : node.input_groups) {
      demand = detail::add_demand(demand, detail::group_demand(spec));
    }
    const std::string excess = detail::budget_excess(demand, node.options.matcher_budget);
    if (!excess.empty()) {
      return reject_node(
          node.id, index, GraphCheck::MatcherBudget,
          resource_exhausted_error(where + "node matcher budget exceeded: " + excess));
    }
    upstreams_.emplace_back(node.descriptor.inputs.size(), 0);
    node_calls_.push_back(index);
    data_->nodes.push_back(std::move(node));
    data_->factories.push_back(std::move(factory));
    return true;
  }

  bool add_edge(OutputPortRef from, InputPortRef to, const std::optional<EdgeOptions>& options,
                std::size_t index) {
    if (skipped(from.node) || skipped(to.node)) {
      return skip(to.node);
    }
    std::string id = from.node + "." + from.port + "->" + to.node + "." + to.port;
    const std::string where = prefix_ + "edge '" + id + "': ";
    const auto fail = [&](GraphCheck check, Status status) {
      skip(to.node);
      return record(GraphElement::Edge, index, check, std::move(status));
    };
    Result<const PortDescriptor*> out = output_port(from, where);
    if (!out.ok()) {
      return fail(GraphCheck::PortRef, out.status());
    }
    Result<const PortDescriptor*> in = input_port(to, where);
    if (!in.ok()) {
      return fail(GraphCheck::PortRef, in.status());
    }
    if (inserted(from.node) || inserted(to.node)) {
      // Not part of the graph as connected (saving and rebuilding would drop the edge).
      return fail(GraphCheck::PortRef,
                  not_found_error(where + "unknown node '" +
                                  (inserted(from.node) ? from.node : to.node) + "'"));
    }
    Result<SchemaMatch> compatible = check_compatible(**out, **in, *schemas_);
    if (!compatible.ok()) {
      return fail(GraphCheck::PortType, prefixed(compatible.status(), where));
    }
    std::shared_ptr<const MemoryDomainConverter> converter;
    if ((*out)->memory_domain != (*in)->memory_domain) {
      converter =
          MemoryDomainConverterRegistry::global().find((*out)->memory_domain, (*in)->memory_domain);
      if (converter == nullptr) {
        return fail(GraphCheck::PortType, prefixed(domain_error(**out, **in), where));
      }
    }
    const bool duplicate =
        std::any_of(data_->edges.begin(), data_->edges.end(),
                    [&id](const GraphEdge& edge) { return edge.id == id; }) ||
        std::any_of(data_->transfers.begin(), data_->transfers.end(),
                    [&id](const GraphTransfer& transfer) { return transfer.edge == id; });
    if (duplicate) {
      return fail(GraphCheck::Duplicate, {StatusCode::AlreadyExists, where + "duplicate edge"});
    }
    Result<EdgeOptions> resolved = resolve(
        options.has_value()
            ? *options
            : detail::default_edge_options(data_->nodes[find(from.node)].type_id, **out, **in),
        **out, **in, where);
    if (!resolved.ok()) {
      return fail(GraphCheck::EdgeOptions, resolved.status());
    }
    if (converter != nullptr) {
      // Copies: the port pointers refer to nodes the insertion may move.
      return insert_transfer(std::move(id), {std::move(from), std::move(to)}, {**out, **in},
                             std::move(converter), std::move(resolved).value(),
                             std::move(compatible).value(), index);
    }
    count_upstream(to);
    data_->edges.push_back(GraphEdge{std::move(id), std::move(from), std::move(to),
                                     std::move(resolved).value(), std::move(compatible).value()});
    return true;
  }

  bool add_input(const std::string& name, const InputPortRef& to,
                 const std::optional<EdgeOptions>& options, std::size_t index) {
    if (skipped(to.node)) {
      return skip(to.node, /*edge=*/false);
    }
    const std::string where = prefix_ + "graph input '" + name + "': ";
    const auto fail = [&](GraphCheck check, Status status) {
      skip(to.node, /*edge=*/false);
      return record(GraphElement::Input, index, check, std::move(status));
    };
    const Status named = check_binding_name(name, data_->inputs, where);
    if (!named.ok()) {
      return fail(GraphCheck::Duplicate, named);
    }
    Result<const PortDescriptor*> in = input_port(to, where);
    if (!in.ok()) {
      return fail(GraphCheck::PortRef, in.status());
    }
    const Status host = device_binding_error(**in);
    if (!host.ok()) {
      return fail(GraphCheck::PortType, prefixed(host, where));
    }
    Result<EdgeOptions> resolved = resolve(options, **in, **in, where);
    if (!resolved.ok()) {
      return fail(GraphCheck::EdgeOptions, resolved.status());
    }
    count_upstream(to);
    data_->inputs.push_back(GraphPortBinding{name, to.node, to.port, std::move(resolved).value()});
    return true;
  }

  bool add_output(const std::string& name, const OutputPortRef& from,
                  const std::optional<EdgeOptions>& options, std::size_t index) {
    if (skipped(from.node)) {
      return true;
    }
    const std::string where = prefix_ + "graph output '" + name + "': ";
    const Status named = check_binding_name(name, data_->outputs, where);
    if (!named.ok()) {
      return record(GraphElement::Output, index, GraphCheck::Duplicate, named);
    }
    Result<const PortDescriptor*> out = output_port(from, where);
    if (!out.ok()) {
      return record(GraphElement::Output, index, GraphCheck::PortRef, out.status());
    }
    const Status host = device_binding_error(**out);
    if (!host.ok()) {
      return record(GraphElement::Output, index, GraphCheck::PortType, prefixed(host, where));
    }
    Result<EdgeOptions> resolved = resolve(
        options.has_value()
            ? *options
            : detail::default_edge_options(data_->nodes[find(from.node)].type_id, **out, **out),
        **out, **out, where);
    if (!resolved.ok()) {
      return record(GraphElement::Output, index, GraphCheck::EdgeOptions, resolved.status());
    }
    data_->outputs.push_back(
        GraphPortBinding{name, from.node, from.port, std::move(resolved).value()});
    return true;
  }

  // Fan-in declarations and required inputs (not checked for nodes with a failed or skipped
  // incoming edge or binding, whose upstream counts are incomplete).
  bool check_inputs() {
    for (std::size_t n = 0; n < data_->nodes.size(); ++n) {
      if (incomplete_.count(data_->nodes[n].id) == 0 &&
          (!check_ports(n) || !check_groups(n) || !check_deadline(n))) {
        return false;
      }
    }
    return true;
  }

  // A Deadline Hint policy needs a budget: the node's or one of its input edges'.
  bool check_deadline(std::size_t n) {
    const GraphNode& node = data_->nodes[n];
    const DeadlineHint hint = node.options.deadline.value_or(node.descriptor.deadline);
    if (hint.on_miss == DeadlineMissPolicy::Continue || hint.budget_ns > 0) {
      return true;
    }
    const bool edge_budget =
        std::any_of(data_->edges.begin(), data_->edges.end(),
                    [&node](const GraphEdge& edge) {
                      return edge.to.node == node.id && edge.options.latency_budget_ns > 0;
                    }) ||
        std::any_of(data_->inputs.begin(), data_->inputs.end(),
                    [&node](const GraphPortBinding& input) {
                      return input.node == node.id && input.options.latency_budget_ns > 0;
                    });
    return edge_budget ||
           record(GraphElement::Node, node_calls_[n], GraphCheck::NodeOptions,
                  invalid_argument_error(
                      prefix_ + "node '" + node.id + "': deadline miss policy " +
                      std::string(deadline_miss_policy_name(hint.on_miss)) +
                      " needs a deadline budget on the node or one of its input edges"));
  }

  bool check_ports(std::size_t n) {
    const GraphNode& node = data_->nodes[n];
    for (std::size_t p = 0; p < node.descriptor.inputs.size(); ++p) {
      const PortDescriptor& port = node.descriptor.inputs[p];
      const std::size_t count = upstreams_[n][p];
      const std::string name = "input port '" + node.id + "." + port.id + "'";
      if (count > 1 && port.fan_in == FanIn::Single &&
          !record(GraphElement::Node, node_calls_[n], GraphCheck::FanIn,
                  invalid_argument_error(prefix_ + name + " has " + std::to_string(count) +
                                         " upstream edges but declares FanIn::Single"))) {
        return false;
      }
      if (count == 0 && port.required &&
          !record(GraphElement::Node, node_calls_[n], GraphCheck::RequiredInput,
                  invalid_argument_error(prefix_ + "required " + name + " is not connected"))) {
        return false;
      }
    }
    return true;
  }

  // Required Input Group ports; a port that is itself required was reported by check_ports.
  bool check_groups(std::size_t n) {
    const GraphNode& node = data_->nodes[n];
    for (const InputGroupSpec& spec : node.input_groups) {
      for (const std::string& port : spec.ports) {
        const std::size_t p = node.descriptor.input_index(port);
        const bool missing = upstreams_[n][p] == 0 &&
                             spec.config.role_of(port) == PortRole::Required &&
                             !node.descriptor.inputs[p].required;
        if (missing && !record(GraphElement::Node, node_calls_[n], GraphCheck::RequiredInput,
                               invalid_argument_error(prefix_ + "input port '" + node.id + "." +
                                                      port + "' is Required in input group '" +
                                                      spec.id + "' but is not connected"))) {
          return false;
        }
      }
    }
    return true;
  }

  // Graph-wide matcher budget (FR-MATCH-023).
  bool check_budget(const MatcherBudget& budget) {
    data_->matcher_budget = budget;
    MatcherBudget demand;
    for (const GraphNode& node : data_->nodes) {
      for (const InputGroupSpec& spec : node.input_groups) {
        demand = detail::add_demand(demand, detail::group_demand(spec));
      }
    }
    const std::string excess = detail::budget_excess(demand, budget);
    if (!excess.empty()) {
      return record(GraphElement::Graph, 0, GraphCheck::MatcherBudget,
                    resource_exhausted_error(prefix_ + "graph matcher budget exceeded: " + excess));
    }
    return true;
  }

  // Whether every node and edge was accepted (the cycle check needs the whole graph).
  bool complete() const noexcept { return failed_nodes_.empty() && !edges_incomplete_; }

  // Kahn's algorithm (lowest index first, so the order is deterministic); reports a cycle.
  bool order() {
    const std::size_t count = data_->nodes.size();
    std::vector<std::vector<std::size_t>> successors(count);
    std::vector<std::vector<std::size_t>> predecessors(count);
    std::vector<std::size_t> indegree(count, 0);
    for (const GraphEdge& edge : data_->edges) {
      const std::size_t from = find(edge.from.node);
      const std::size_t to = find(edge.to.node);
      successors[from].push_back(to);
      predecessors[to].push_back(from);
      ++indegree[to];
    }
    std::set<std::size_t> ready;
    for (std::size_t n = 0; n < count; ++n) {
      if (indegree[n] == 0) {
        ready.insert(n);
      }
    }
    std::vector<std::size_t>& topo = data_->topological_order;
    while (!ready.empty()) {
      const std::size_t n = *ready.begin();
      ready.erase(ready.begin());
      topo.push_back(n);
      for (const std::size_t next : successors[n]) {
        if (--indegree[next] == 0) {
          ready.insert(next);
        }
      }
    }
    if (topo.size() == count) {
      return true;
    }
    return record(GraphElement::Graph, 0, GraphCheck::Cycle,
                  invalid_argument_error(prefix_ + "graph contains a cycle: " +
                                         describe_cycle(predecessors, indegree) +
                                         " (feedback loops are not supported in this release)"));
  }

  std::shared_ptr<detail::GraphData> finish(std::string name) {
    data_->schemas = referenced_schemas();
    data_->name = std::move(name);
    data_->revision = next_revision();
    return std::move(data_);
  }

 private:
  static constexpr std::size_t kMissing = static_cast<std::size_t>(-1);

  // The registered schemas the ports of the accepted nodes name, by ascending ID.
  std::vector<SchemaInfo> referenced_schemas() const {
    std::map<std::uint32_t, SchemaInfo> found;
    for (const GraphNode& node : data_->nodes) {
      for (const std::vector<PortDescriptor>* ports :
           {&node.descriptor.inputs, &node.descriptor.outputs}) {
        for (const PortDescriptor& port : *ports) {
          if (port.schema_id == 0 || found.count(port.schema_id) != 0) {
            continue;
          }
          if (std::optional<SchemaInfo> info = schemas_->find(port.schema_id)) {
            found.emplace(port.schema_id, std::move(*info));
          }
        }
      }
    }
    std::vector<SchemaInfo> out;
    out.reserve(found.size());
    for (auto& entry : found) {
      out.push_back(std::move(entry.second));
    }
    return out;
  }

  // A node ID no accepted node has, after some node with it was rejected (a duplicate ID
  // of an accepted node resolves to that node).
  bool skipped(const std::string& node) const {
    return failed_nodes_.count(node) != 0 && find(node) == kMissing;
  }

  // An edge (`edge`) or graph input binding into `node` was not added: its input counts
  // are incomplete, and for an edge the topology too.
  bool skip(const std::string& node, bool edge = true) {
    incomplete_.insert(node);
    edges_incomplete_ = edges_incomplete_ || edge;
    return true;
  }

  // A transfer node inserted on an earlier edge.
  bool inserted(std::string_view id) const noexcept {
    return std::any_of(data_->transfers.begin(), data_->transfers.end(),
                       [id](const GraphTransfer& transfer) { return transfer.node == id; });
  }

  std::size_t find(std::string_view id) const noexcept {
    for (std::size_t i = 0; i < data_->nodes.size(); ++i) {
      if (data_->nodes[i].id == id) {
        return i;
      }
    }
    return kMissing;
  }

  Result<const PortDescriptor*> output_port(const OutputPortRef& ref, const std::string& where) {
    const std::size_t n = find(ref.node);
    if (n == kMissing) {
      return not_found_error(where + "unknown node '" + ref.node + "'");
    }
    const NodeDescriptor& descriptor = data_->nodes[n].descriptor;
    const std::size_t p = descriptor.output_index(ref.port);
    if (p == NodeDescriptor::kNoPort) {
      return not_found_error(where + "node '" + ref.node + "' (type " + descriptor.type_id +
                             ") has no output port '" + ref.port + "'");
    }
    return &descriptor.outputs[p];
  }

  Result<const PortDescriptor*> input_port(const InputPortRef& ref, const std::string& where) {
    const std::size_t n = find(ref.node);
    if (n == kMissing) {
      return not_found_error(where + "unknown node '" + ref.node + "'");
    }
    const NodeDescriptor& descriptor = data_->nodes[n].descriptor;
    const std::size_t p = descriptor.input_index(ref.port);
    if (p == NodeDescriptor::kNoPort) {
      return not_found_error(where + "node '" + ref.node + "' (type " + descriptor.type_id +
                             ") has no input port '" + ref.port + "'");
    }
    return &descriptor.inputs[p];
  }

  void count_upstream(const InputPortRef& ref) {
    const std::size_t n = find(ref.node);
    ++upstreams_[n][data_->nodes[n].descriptor.input_index(ref.port)];
  }

  struct EdgeEnds {
    OutputPortRef from;
    InputPortRef to;
  };
  struct EdgePorts {
    PortDescriptor out;
    PortDescriptor in;
  };

  // Runs edge `id` through a new transfer node (FR-DATA-011): the edge into it keeps the ID
  // and `options`, the edge out of it gets the transfer default (one packet), so the first
  // edge decides the queueing.
  bool insert_transfer(std::string id, EdgeEnds ends, const EdgePorts& ports,
                       std::shared_ptr<const MemoryDomainConverter> converter, EdgeOptions options,
                       SchemaMatch schema, std::size_t index) {
    const std::string base = "fe-transfer-" + ends.from.node + "-" + ends.from.port + "-" +
                             ends.to.node + "-" + ends.to.port;
    std::string node_id = base;
    for (std::size_t n = 2; find(node_id) != kMissing || failed_nodes_.count(node_id) != 0; ++n) {
      node_id = base + "-" + std::to_string(n);
    }
    // The output carries the producer's data, in the consumer's domain and traffic class.
    PortDescriptor output = ports.out;
    output.memory_domain = ports.in.memory_domain;
    output.traffic_class = ports.in.traffic_class;
    GraphNode node{node_id,
                   std::string(kTransferNodeType),
                   detail::transfer_descriptor(ports.out, output),
                   {},
                   {}};
    node.options.config
        .set("from", ParamValue{std::string(memory_domain_name(ports.out.memory_domain))})
        .set("to", ParamValue{std::string(memory_domain_name(ports.in.memory_domain))});
    if (!add_node(std::move(node), detail::transfer_factory(std::move(converter)), index)) {
      return false;
    }
    if (find(node_id) == kMissing) {
      return skip(ends.to.node);  // rejected (and recorded) while collecting every problem
    }
    const InputPortRef into{node_id, "in"};
    const OutputPortRef out_of{node_id, "out"};
    EdgeOptions onward = detail::default_edge_options(kTransferNodeType, output, ports.in);
    // Deadline Hint: the consumer's packets keep the edge's budget (EdgeOptions).
    onward.latency_budget_ns = options.latency_budget_ns;
    count_upstream(into);
    data_->edges.push_back(GraphEdge{id, ends.from, into, std::move(options), std::move(schema)});
    count_upstream(ends.to);
    data_->edges.push_back(GraphEdge{node_id + ".out->" + ends.to.node + "." + ends.to.port,
                                     out_of,
                                     ends.to,
                                     std::move(onward),
                                     {}});
    data_->transfers.push_back(GraphTransfer{std::move(node_id), std::move(id),
                                             std::move(ends.from), std::move(ends.to),
                                             ports.out.memory_domain, ports.in.memory_domain});
    return true;
  }

  // `from`/`to` are the producing and consuming ports (the same port for graph bindings).
  static Result<EdgeOptions> resolve(const std::optional<EdgeOptions>& options,
                                     const PortDescriptor& from, const PortDescriptor& to,
                                     const std::string& where) {
    EdgeOptions resolved = options.has_value() ? *options : EdgeOptions::defaults_for(from, to);
    const Status valid =
        validate_edge_options(resolved, from.traffic_class, to.traffic_class, from.memory_domain);
    if (!valid.ok()) {
      return prefixed(valid, where);
    }
    return resolved;
  }

  static Status check_binding_name(const std::string& name,
                                   const std::vector<GraphPortBinding>& existing,
                                   const std::string& where) {
    if (!detail::is_identifier(name)) {
      return invalid_argument_error(where + "invalid name");
    }
    for (const GraphPortBinding& binding : existing) {
      if (binding.name == name) {
        return {StatusCode::AlreadyExists, where + "duplicate name"};
      }
    }
    return {};
  }

  // Every node left with indegree > 0 has a predecessor that is also left, so walking
  // predecessors must revisit a node; the revisited stretch is a cycle.
  std::string describe_cycle(const std::vector<std::vector<std::size_t>>& predecessors,
                             const std::vector<std::size_t>& indegree) const {
    std::size_t current = 0;
    while (indegree[current] == 0) {
      ++current;
    }
    std::vector<std::size_t> path;
    std::vector<bool> seen(indegree.size(), false);
    while (!seen[current]) {
      seen[current] = true;
      path.push_back(current);
      for (const std::size_t pred : predecessors[current]) {
        if (indegree[pred] > 0) {
          current = pred;
          break;
        }
      }
    }
    // `path` runs against the edges; the cycle starts where `current` was first seen.
    const auto start = std::find(path.begin(), path.end(), current);
    std::vector<std::size_t> cycle(start, path.end());
    std::reverse(cycle.begin(), cycle.end());
    std::string text;
    for (const std::size_t n : cycle) {
      text += data_->nodes[n].id + " -> ";
    }
    return text + data_->nodes[cycle.front()].id;
  }

  std::string prefix_;
  bool collect_;
  const SchemaRegistry* schemas_;
  std::vector<GraphIssue> issues_;
  std::shared_ptr<detail::GraphData> data_ = std::make_shared<detail::GraphData>();
  // Upstream edge count per node input port.
  std::vector<std::vector<std::size_t>> upstreams_;
  // add_node() call index of every accepted node (parallel to data_->nodes).
  std::vector<std::size_t> node_calls_;
  // Nodes that were not accepted, and nodes with an incoming edge/binding not added.
  std::set<std::string, std::less<>> failed_nodes_;
  std::set<std::string, std::less<>> incomplete_;
  bool edges_incomplete_ = false;
};

}  // namespace detail

std::string_view graph_element_name(GraphElement element) noexcept {
  switch (element) {
    case GraphElement::Graph:
      return "Graph";
    case GraphElement::Node:
      return "Node";
    case GraphElement::Edge:
      return "Edge";
    case GraphElement::Input:
      return "Input";
    case GraphElement::Output:
      return "Output";
  }
  return "Unknown";
}

std::string_view graph_check_name(GraphCheck check) noexcept {
  switch (check) {
    case GraphCheck::GraphName:
      return "GraphName";
    case GraphCheck::NodeId:
      return "NodeId";
    case GraphCheck::NodeType:
      return "NodeType";
    case GraphCheck::Params:
      return "Params";
    case GraphCheck::NodeOptions:
      return "NodeOptions";
    case GraphCheck::InputGroup:
      return "InputGroup";
    case GraphCheck::MatcherBudget:
      return "MatcherBudget";
    case GraphCheck::PortRef:
      return "PortRef";
    case GraphCheck::PortType:
      return "PortType";
    case GraphCheck::Duplicate:
      return "Duplicate";
    case GraphCheck::EdgeOptions:
      return "EdgeOptions";
    case GraphCheck::FanIn:
      return "FanIn";
    case GraphCheck::RequiredInput:
      return "RequiredInput";
    case GraphCheck::Cycle:
      return "Cycle";
  }
  return "Unknown";
}

std::string_view queue_full_policy_name(QueueFullPolicy policy) noexcept {
  switch (policy) {
    case QueueFullPolicy::Block:
      return "Block";
    case QueueFullPolicy::DropOldest:
      return "DropOldest";
    case QueueFullPolicy::DropNewest:
      return "DropNewest";
    case QueueFullPolicy::LatestOnly:
      return "LatestOnly";
    case QueueFullPolicy::Sample:
      return "Sample";
    case QueueFullPolicy::Coalesce:
      return "Coalesce";
    case QueueFullPolicy::SpillToDisk:
      return "SpillToDisk";
    case QueueFullPolicy::Fail:
      return "Fail";
  }
  return "Unknown";
}

EdgeOptions EdgeOptions::with_policy(QueueFullPolicy policy, std::size_t max_packets) {
  EdgeOptions options;
  options.policy = policy;
  options.max_packets = max_packets;
  return options;
}

EdgeOptions EdgeOptions::defaults_for(const PortDescriptor& from, const PortDescriptor& to) {
  // Defaults follow the stricter end.
  return defaults_for(must_not_drop(to.traffic_class) ? to.traffic_class : from.traffic_class);
}

EdgeOptions EdgeOptions::defaults_for(TrafficClass traffic_class) {
  switch (traffic_class) {
    case TrafficClass::Data:
      return with_policy(QueueFullPolicy::Block, 16);
    case TrafficClass::Preview:
      return with_policy(QueueFullPolicy::LatestOnly, 1);
    case TrafficClass::Control:
    case TrafficClass::State:
      return with_policy(QueueFullPolicy::Block, 64);
  }
  return {};
}

// ---- GraphRevision ----

GraphRevision::GraphRevision(std::shared_ptr<const detail::GraphData> data) noexcept
    : data_(std::move(data)) {}

const std::string& GraphRevision::name() const noexcept {
  return data_->name;
}
std::uint64_t GraphRevision::revision() const noexcept {
  return data_->revision;
}
const std::vector<GraphNode>& GraphRevision::nodes() const noexcept {
  return data_->nodes;
}
const std::vector<GraphEdge>& GraphRevision::edges() const noexcept {
  return data_->edges;
}
const std::vector<GraphPortBinding>& GraphRevision::inputs() const noexcept {
  return data_->inputs;
}
const std::vector<GraphPortBinding>& GraphRevision::outputs() const noexcept {
  return data_->outputs;
}
const std::vector<GraphTransfer>& GraphRevision::transfers() const noexcept {
  return data_->transfers;
}

const std::vector<SchemaInfo>& GraphRevision::schemas() const noexcept {
  return data_->schemas;
}

const SchemaInfo* GraphRevision::find_schema(std::uint32_t id) const noexcept {
  for (const SchemaInfo& info : data_->schemas) {
    if (info.id == id) {
      return &info;
    }
  }
  return nullptr;
}
const std::vector<std::size_t>& GraphRevision::topological_order() const noexcept {
  return data_->topological_order;
}
const MatcherBudget& GraphRevision::matcher_budget() const noexcept {
  return data_->matcher_budget;
}
MatcherBudget GraphRevision::matcher_demand() const noexcept {
  MatcherBudget demand;
  for (const GraphNode& node : data_->nodes) {
    for (const InputGroupSpec& spec : node.input_groups) {
      demand = detail::add_demand(demand, detail::group_demand(spec));
    }
  }
  return demand;
}

const GraphNode* GraphRevision::find_node(std::string_view id) const noexcept {
  for (const GraphNode& node : data_->nodes) {
    if (node.id == id) {
      return &node;
    }
  }
  return nullptr;
}

// ---- GraphBuilder ----

GraphBuilder::GraphBuilder(std::string name, const NodeRegistry& registry)
    : name_(std::move(name)), registry_(&registry) {}

GraphBuilder::GraphBuilder(const GraphRevision& base, const NodeRegistry& registry)
    : name_(base.name()), registry_(&registry), matcher_budget_(base.matcher_budget()) {
  const detail::GraphData& data = detail::GraphAccess::data(base);
  // Inserted transfer nodes are left out and their edges connected as they were: build()
  // inserts them again.
  const auto inserted = [&data](const std::string& node) -> const GraphTransfer* {
    for (const GraphTransfer& transfer : data.transfers) {
      if (transfer.node == node) {
        return &transfer;
      }
    }
    return nullptr;
  };
  for (std::size_t i = 0; i < data.nodes.size(); ++i) {
    const GraphNode& node = data.nodes[i];
    if (inserted(node.id) == nullptr) {
      nodes_.push_back(
          PendingNode{node.id, node.type_id, node.options, node.descriptor, data.factories[i]});
    }
  }
  for (const GraphEdge& edge : data.edges) {
    if (const GraphTransfer* transfer = inserted(edge.to.node)) {
      edges_.push_back(PendingEdge{transfer->from, transfer->to, edge.options});
    } else if (inserted(edge.from.node) == nullptr) {
      edges_.push_back(PendingEdge{edge.from, edge.to, edge.options});
    }
  }
  for (const GraphPortBinding& binding : data.inputs) {
    inputs_.push_back(PendingBinding{binding.name, binding.node, binding.port, binding.options});
  }
  for (const GraphPortBinding& binding : data.outputs) {
    outputs_.push_back(PendingBinding{binding.name, binding.node, binding.port, binding.options});
  }
}

GraphBuilder& GraphBuilder::add_node(std::string id, std::string type_id, NodeOptions options) {
  nodes_.push_back(PendingNode{std::move(id), std::move(type_id), std::move(options), {}, {}});
  return *this;
}

GraphBuilder& GraphBuilder::connect(OutputPortRef from, InputPortRef to,
                                    std::optional<EdgeOptions> options) {
  edges_.push_back(PendingEdge{std::move(from), std::move(to), std::move(options)});
  return *this;
}

GraphBuilder& GraphBuilder::add_input(std::string name, InputPortRef to,
                                      std::optional<EdgeOptions> options) {
  inputs_.push_back(
      PendingBinding{std::move(name), std::move(to.node), std::move(to.port), std::move(options)});
  return *this;
}

GraphBuilder& GraphBuilder::add_output(std::string name, OutputPortRef from,
                                       std::optional<EdgeOptions> options) {
  outputs_.push_back(PendingBinding{std::move(name), std::move(from.node), std::move(from.port),
                                    std::move(options)});
  return *this;
}

GraphBuilder& GraphBuilder::set_matcher_budget(MatcherBudget budget) {
  matcher_budget_ = budget;
  return *this;
}

bool GraphBuilder::add_nodes(detail::Validator& validator) const {
  for (std::size_t i = 0; i < nodes_.size(); ++i) {
    const PendingNode& pending = nodes_[i];
    GraphNode node{pending.id, pending.type_id, {}, pending.options, {}};
    NodeFactory factory = pending.factory;
    Status resolved;
    GraphCheck check = GraphCheck::NodeType;
    if (pending.descriptor.has_value()) {
      node.descriptor = *pending.descriptor;
    } else if (pending.type_id == kTransferNodeType) {
      resolved = resolve_transfer(pending.options.config, node.descriptor, factory, check);
    } else {
      resolved = resolve_registered(*registry_, pending.type_id, node.descriptor, factory);
    }
    if (!resolved.ok()) {
      if (!validator.reject_node(
              pending.id, i, check,
              prefixed(resolved, validator.prefix() + "node '" + pending.id + "': "))) {
        return false;
      }
      continue;
    }
    // Graph-layer parameter values must be declared and pass the schema. The node is still
    // added when checking everything: its edges do not depend on its values.
    const Status values = detail::check_layer(node.descriptor.params, node.options.config,
                                              validator.prefix() + "node '" + pending.id + "'");
    if (!values.ok() && !validator.record(GraphElement::Node, i, GraphCheck::Params, values)) {
      return false;
    }
    if (!validator.add_node(std::move(node), std::move(factory), i)) {
      return false;
    }
  }
  return true;
}

bool GraphBuilder::add_connections(detail::Validator& validator) const {
  for (std::size_t i = 0; i < edges_.size(); ++i) {
    const PendingEdge& edge = edges_[i];
    if (!validator.add_edge(edge.from, edge.to, edge.options, i)) {
      return false;
    }
  }
  for (std::size_t i = 0; i < inputs_.size(); ++i) {
    const PendingBinding& binding = inputs_[i];
    if (!validator.add_input(binding.name, InputPortRef{binding.node, binding.port},
                             binding.options, i)) {
      return false;
    }
  }
  for (std::size_t i = 0; i < outputs_.size(); ++i) {
    const PendingBinding& binding = outputs_[i];
    if (!validator.add_output(binding.name, OutputPortRef{binding.node, binding.port},
                              binding.options, i)) {
      return false;
    }
  }
  return true;
}

bool GraphBuilder::run_checks(detail::Validator& validator) const {
  if (name_.empty() && !validator.record(GraphElement::Graph, 0, GraphCheck::GraphName,
                                         invalid_argument_error("graph name must not be empty"))) {
    return false;
  }
  if (!add_nodes(validator) || !add_connections(validator) || !validator.check_inputs() ||
      !validator.check_budget(matcher_budget_)) {
    return false;
  }
  if (validator.complete() && !validator.order()) {
    return false;
  }
  return validator.issues().empty();
}

Result<GraphRevision> GraphBuilder::build() const {
  detail::Validator validator(name_, /*collect=*/false, registry_->schemas());
  if (!run_checks(validator)) {
    return validator.issues().front().status;
  }
  return detail::GraphAccess::make(validator.finish(name_));
}

std::vector<GraphIssue> GraphBuilder::check() const {
  detail::Validator validator(name_, /*collect=*/true, registry_->schemas());
  run_checks(validator);
  return std::move(validator.issues());
}

}  // namespace fe
