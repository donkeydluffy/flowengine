#include "flowengine/graph.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"

#include "internal/config_resolve.h"
#include "internal/graph_data.h"
#include "internal/identifiers.h"
#include "internal/input_group_config.h"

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

Status check_compatible(const PortDescriptor& out, const PortDescriptor& in) {
  const bool any = out.data_type == kAnyDataType || in.data_type == kAnyDataType;
  if (!any && out.data_type != in.data_type) {
    return invalid_argument_error("output type " + type_text(out) +
                                  " is not compatible with input type " + type_text(in));
  }
  if (out.schema_id != 0 && in.schema_id != 0) {
    const bool versions_differ = out.schema_version != 0 && in.schema_version != 0 &&
                                 out.schema_version != in.schema_version;
    if (out.schema_id != in.schema_id || versions_differ) {
      return invalid_argument_error("output schema " + type_text(out) +
                                    " does not match input schema " + type_text(in));
    }
  }
  if (out.memory_domain != in.memory_domain) {
    return invalid_argument_error(
        "memory domains differ (" + std::string(memory_domain_name(out.memory_domain)) + " -> " +
        std::string(memory_domain_name(in.memory_domain)) + "); insert an explicit transfer node");
  }
  return {};
}

Status prefixed(const Status& status, const std::string& prefix) {
  return {status.code(), prefix + status.message()};
}

}  // namespace

namespace detail {

// Validation state for one GraphBuilder::build() call.
class Validator {
 public:
  explicit Validator(std::string graph_name) : prefix_("graph '" + std::move(graph_name) + "': ") {}

  const std::string& prefix() const noexcept { return prefix_; }

  Status add_node(GraphNode node, NodeFactory factory) {
    if (!detail::is_identifier(node.id)) {
      return invalid_argument_error(prefix_ + "invalid node id '" + node.id + "'");
    }
    if (find(node.id) != kMissing) {
      return {StatusCode::AlreadyExists, prefix_ + "duplicate node id '" + node.id + "'"};
    }
    const std::string where = prefix_ + "node '" + node.id + "': ";
    const LifecycleTimeouts& timeouts = node.options.lifecycle;
    if (node.options.activation_timeout_ns < 0 || timeouts.configure_ns < 0 ||
        timeouts.prepare_ns < 0 || timeouts.initialize_state_ns < 0 || timeouts.warmup_ns < 0 ||
        timeouts.start_ns < 0 || timeouts.flush_ns < 0 || timeouts.stop_ns < 0) {
      return invalid_argument_error(where + "timeouts must not be negative");
    }
    Result<std::vector<InputGroupSpec>> groups =
        detail::resolve_input_groups(node.descriptor, node.options);
    if (!groups.ok()) {
      return prefixed(groups.status(), where);
    }
    node.input_groups = std::move(groups).value();
    MatcherBudget demand;
    for (const InputGroupSpec& spec : node.input_groups) {
      demand = detail::add_demand(demand, detail::group_demand(spec));
    }
    const std::string excess = detail::budget_excess(demand, node.options.matcher_budget);
    if (!excess.empty()) {
      return resource_exhausted_error(where + "node matcher budget exceeded: " + excess);
    }
    upstreams_.emplace_back(node.descriptor.inputs.size(), 0);
    data_->nodes.push_back(std::move(node));
    data_->factories.push_back(std::move(factory));
    return {};
  }

  Status add_edge(OutputPortRef from, InputPortRef to, const std::optional<EdgeOptions>& options) {
    std::string id = from.node + "." + from.port + "->" + to.node + "." + to.port;
    const std::string where = prefix_ + "edge '" + id + "': ";
    FE_ASSIGN_OR_RETURN(const PortDescriptor* out, output_port(from, where));
    FE_ASSIGN_OR_RETURN(const PortDescriptor* in, input_port(to, where));
    const Status compatible = check_compatible(*out, *in);
    if (!compatible.ok()) {
      return prefixed(compatible, where);
    }
    for (const GraphEdge& edge : data_->edges) {
      if (edge.id == id) {
        return {StatusCode::AlreadyExists, where + "duplicate edge"};
      }
    }
    FE_ASSIGN_OR_RETURN(EdgeOptions resolved, resolve(options, *out, *in, where));
    count_upstream(to);
    data_->edges.push_back(GraphEdge{std::move(id), std::move(from), std::move(to), resolved});
    return {};
  }

  Status add_input(const std::string& name, const InputPortRef& to,
                   const std::optional<EdgeOptions>& options) {
    const std::string where = prefix_ + "graph input '" + name + "': ";
    FE_RETURN_IF_ERROR(check_binding_name(name, data_->inputs, where));
    FE_ASSIGN_OR_RETURN(const PortDescriptor* in, input_port(to, where));
    FE_ASSIGN_OR_RETURN(EdgeOptions resolved, resolve(options, *in, *in, where));
    count_upstream(to);
    data_->inputs.push_back(GraphPortBinding{name, to.node, to.port, resolved});
    return {};
  }

  Status add_output(const std::string& name, const OutputPortRef& from,
                    const std::optional<EdgeOptions>& options) {
    const std::string where = prefix_ + "graph output '" + name + "': ";
    FE_RETURN_IF_ERROR(check_binding_name(name, data_->outputs, where));
    FE_ASSIGN_OR_RETURN(const PortDescriptor* out, output_port(from, where));
    FE_ASSIGN_OR_RETURN(EdgeOptions resolved, resolve(options, *out, *out, where));
    data_->outputs.push_back(GraphPortBinding{name, from.node, from.port, resolved});
    return {};
  }

  // Fan-in declarations and required inputs.
  Status check_inputs() const {
    for (std::size_t n = 0; n < data_->nodes.size(); ++n) {
      const GraphNode& node = data_->nodes[n];
      for (std::size_t p = 0; p < node.descriptor.inputs.size(); ++p) {
        const PortDescriptor& port = node.descriptor.inputs[p];
        const std::size_t count = upstreams_[n][p];
        const std::string name = "input port '" + node.id + "." + port.id + "'";
        if (count > 1 && port.fan_in == FanIn::Single) {
          return invalid_argument_error(prefix_ + name + " has " + std::to_string(count) +
                                        " upstream edges but declares FanIn::Single");
        }
        if (count == 0 && port.required) {
          return invalid_argument_error(prefix_ + "required " + name + " is not connected");
        }
      }
      for (const InputGroupSpec& spec : node.input_groups) {
        for (const std::string& port : spec.ports) {
          const std::size_t p = node.descriptor.input_index(port);
          if (upstreams_[n][p] == 0 && spec.config.role_of(port) == PortRole::Required) {
            return invalid_argument_error(prefix_ + "input port '" + node.id + "." + port +
                                          "' is Required in input group '" + spec.id +
                                          "' but is not connected");
          }
        }
      }
    }
    return {};
  }

  // Graph-wide matcher budget (FR-MATCH-023).
  Status check_budget(const MatcherBudget& budget) {
    data_->matcher_budget = budget;
    MatcherBudget demand;
    for (const GraphNode& node : data_->nodes) {
      for (const InputGroupSpec& spec : node.input_groups) {
        demand = detail::add_demand(demand, detail::group_demand(spec));
      }
    }
    const std::string excess = detail::budget_excess(demand, budget);
    if (!excess.empty()) {
      return resource_exhausted_error(prefix_ + "graph matcher budget exceeded: " + excess);
    }
    return {};
  }

  // Kahn's algorithm (lowest index first, so the order is deterministic); reports a cycle.
  Status order() {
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
      return {};
    }
    return invalid_argument_error(
        prefix_ + "graph contains a cycle: " + describe_cycle(predecessors, indegree) +
        " (feedback loops are not supported in this release)");
  }

  std::shared_ptr<detail::GraphData> finish(std::string name) {
    data_->name = std::move(name);
    data_->revision = next_revision();
    return std::move(data_);
  }

 private:
  static constexpr std::size_t kMissing = static_cast<std::size_t>(-1);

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

  // `from`/`to` are the producing and consuming ports (the same port for graph bindings).
  static Result<EdgeOptions> resolve(const std::optional<EdgeOptions>& options,
                                     const PortDescriptor& from, const PortDescriptor& to,
                                     const std::string& where) {
    // Defaults follow the stricter end: data headed to a Control/State input is never
    // dropped by default.
    const TrafficClass default_class =
        must_not_drop(to.traffic_class) ? to.traffic_class : from.traffic_class;
    EdgeOptions resolved =
        options.has_value() ? *options : EdgeOptions::defaults_for(default_class);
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
  std::shared_ptr<detail::GraphData> data_ = std::make_shared<detail::GraphData>();
  // Upstream edge count per node input port.
  std::vector<std::vector<std::size_t>> upstreams_;
};

}  // namespace detail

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
  for (std::size_t i = 0; i < data.nodes.size(); ++i) {
    const GraphNode& node = data.nodes[i];
    nodes_.push_back(
        PendingNode{node.id, node.type_id, node.options, node.descriptor, data.factories[i]});
  }
  for (const GraphEdge& edge : data.edges) {
    edges_.push_back(PendingEdge{edge.from, edge.to, edge.options});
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

Status GraphBuilder::add_nodes(detail::Validator& validator) const {
  for (const PendingNode& pending : nodes_) {
    GraphNode node{pending.id, pending.type_id, {}, pending.options, {}};
    NodeFactory factory = pending.factory;
    if (pending.descriptor.has_value()) {
      node.descriptor = *pending.descriptor;
    } else {
      Result<NodeDescriptor> descriptor = registry_->descriptor(pending.type_id);
      Result<NodeFactory> registered = registry_->factory(pending.type_id);
      if (!descriptor.ok() || !registered.ok()) {
        return prefixed(descriptor.ok() ? registered.status() : descriptor.status(),
                        validator.prefix() + "node '" + pending.id + "': ");
      }
      node.descriptor = std::move(descriptor).value();
      factory = std::move(registered).value();
    }
    // Graph-layer parameter values must be declared and pass the schema.
    FE_RETURN_IF_ERROR(detail::check_layer(node.descriptor.params, node.options.config,
                                           validator.prefix() + "node '" + pending.id + "'"));
    FE_RETURN_IF_ERROR(validator.add_node(std::move(node), std::move(factory)));
  }
  return {};
}

Status GraphBuilder::add_connections(detail::Validator& validator) const {
  for (const PendingEdge& edge : edges_) {
    FE_RETURN_IF_ERROR(validator.add_edge(edge.from, edge.to, edge.options));
  }
  for (const PendingBinding& binding : inputs_) {
    FE_RETURN_IF_ERROR(validator.add_input(binding.name, InputPortRef{binding.node, binding.port},
                                           binding.options));
  }
  for (const PendingBinding& binding : outputs_) {
    FE_RETURN_IF_ERROR(validator.add_output(binding.name, OutputPortRef{binding.node, binding.port},
                                            binding.options));
  }
  return {};
}

Result<GraphRevision> GraphBuilder::build() const {
  if (name_.empty()) {
    return invalid_argument_error("graph name must not be empty");
  }
  detail::Validator validator(name_);
  FE_RETURN_IF_ERROR(add_nodes(validator));
  FE_RETURN_IF_ERROR(add_connections(validator));
  FE_RETURN_IF_ERROR(validator.check_inputs());
  FE_RETURN_IF_ERROR(validator.check_budget(matcher_budget_));
  FE_RETURN_IF_ERROR(validator.order());
  return detail::GraphAccess::make(validator.finish(name_));
}

}  // namespace fe
