#include "recording/replay_graph.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/graph.h"
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/operation.h"
#include "flowengine/recording/reader.h"
#include "flowengine/recording/recording.h"
#include "flowengine/recording/replay.h"
#include "flowengine/schema_registry.h"
#include "flowengine/status.h"

#include "internal/graph_data.h"

namespace fe::recording::detail {

namespace {

constexpr std::string_view kGraphInputPrefix = "input:";
constexpr std::string_view kGraphOutputPrefix = "output:";

bool starts_with(std::string_view text, std::string_view prefix) {
  return text.substr(0, prefix.size()) == prefix;
}

std::string port_name(std::string_view node, std::string_view port) {
  return std::string(node) + "." + std::string(port);
}

// Stands in for a node with side effects (FR-REPLAY-005): same ports, consumes its inputs,
// emits nothing, refuses its operations.
class SideEffectStub final : public Node {
 public:
  SideEffectStub(SideEffect effect, bool source, std::string_view label)
      : effect_(effect), source_(source), label_(label) {}

  Status start(LifecycleContext& ctx) override {
    ctx.log(LogLevel::Info, label_ + ": side effects (" + std::string(side_effect_name(effect_)) +
                                ") disabled: inputs are consumed, nothing is emitted");
    return {};
  }
  Status process(ProcessContext& ctx) override {
    if (source_) {
      ctx.source_done();
    }
    return {};
  }
  Status invoke(OperationContext& ctx) override {
    return {StatusCode::PermissionDenied, label_ + ": operation '" + std::string(ctx.operation()) +
                                              "' is disabled: the node declares side effects (" +
                                              std::string(side_effect_name(effect_)) + "); " +
                                              label_ + " with side effects allowed to run it"};
  }

 private:
  SideEffect effect_;
  bool source_;
  std::string label_;
};

// The data type and schema of the port a channel's packets were emitted on.
struct RecordedType {
  std::string data_type{kAnyDataType};
  std::uint32_t schema_id = 0;
  std::uint32_t schema_version = 0;
};

const RecordedNode* recorded_node(const RecordingInfo& recording, const RecordedChannel& channel,
                                  std::string_view id) {
  for (const RecordedGraph& graph : recording.graphs) {
    if (graph.name != channel.graph || graph.revision != channel.graph_revision) {
      continue;
    }
    for (const RecordedNode& node : graph.nodes) {
      if (node.id == id) {
        return &node;
      }
    }
  }
  return nullptr;
}

// Unknown (any) when the recording lacks the graph record.
RecordedType recorded_type(const RecordingInfo& recording, const RecordedChannel& channel) {
  // A graph input's packets have the type of the port it is bound to.
  const bool input = starts_with(channel.from_node, kGraphInputPrefix);
  const RecordedNode* node =
      recorded_node(recording, channel, input ? channel.to_node : channel.from_node);
  RecordedType type;
  if (node == nullptr) {
    return type;
  }
  for (const RecordedPort& port : input ? node->inputs : node->outputs) {
    if (port.id == (input ? channel.to_port : channel.from_port)) {
      type.data_type = port.data_type;
      type.schema_id = port.schema_id;
      type.schema_version = port.schema_version;
    }
  }
  return type;
}

std::string type_text(std::string_view data_type, std::uint32_t schema_id,
                      std::uint32_t schema_version) {
  return "data type '" + std::string(data_type) + "', schema " + std::to_string(schema_id) + " v" +
         std::to_string(schema_version);
}

// The edge rules of flowengine/graph.h, plus host memory: replayed payloads are restored
// into the reader's host pool.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): label first, then the channel.
// `schema` is the registered entry of the port's schema ID in the replayed graph, if any.
Status check_compatible(std::string_view label, const RecordedChannel& channel,
                        const RecordedType& type, const InputPortRef& target,
                        const PortDescriptor& port, const SchemaInfo* schema) {
  const bool types = type.data_type == kAnyDataType || port.data_type == kAnyDataType ||
                     type.data_type == port.data_type;
  PortDescriptor recorded;
  recorded.schema_id = type.schema_id;
  recorded.schema_version = type.schema_version;
  const Result<SchemaMatch> schemas = match_schema(recorded, port, schema);
  if (!types || !schemas.ok()) {
    return invalid_argument_error(
        std::string(label) + ": channel " + std::to_string(channel.id) + " (" +
        port_name(channel.from_node, channel.from_port) + ", " +
        type_text(type.data_type, type.schema_id, type.schema_version) +
        ") is not compatible with input port '" + port_name(target.node, target.port) + "' (" +
        type_text(port.data_type, port.schema_id, port.schema_version) + ")" +
        (schemas.ok() ? std::string() : ": " + schemas.status().message()));
  }
  if (port.memory_domain != MemoryDomain::HostHeap) {
    return invalid_argument_error(std::string(label) + ": input port '" +
                                  port_name(target.node, target.port) +
                                  "' takes another memory domain than host memory, where "
                                  "replayed payloads are restored");
  }
  return {};
}

// The working topology: what remains of the graph's edges, bindings and nodes.
struct Topology {
  explicit Topology(const GraphRevision& revision)
      : graph(&revision),
        nodes(revision.nodes().size(), true),
        edges(revision.edges().size(), true),
        inputs(revision.inputs().size(), true),
        outputs(revision.outputs().size(), true) {}

  std::size_t node_index(std::string_view id) const {
    for (std::size_t i = 0; i < graph->nodes().size(); ++i) {
      if (graph->nodes()[i].id == id) {
        return i;
      }
    }
    return graph->nodes().size();
  }

  // Removes every edge and graph input binding into `port`.
  void cut(const InputPortRef& port) {
    for (std::size_t e = 0; e < edges.size(); ++e) {
      const GraphEdge& edge = graph->edges()[e];
      if (edge.to.node == port.node && edge.to.port == port.port) {
        edges[e] = false;
      }
    }
    for (std::size_t i = 0; i < inputs.size(); ++i) {
      const GraphPortBinding& binding = graph->inputs()[i];
      if (binding.node == port.node && binding.port == port.port) {
        inputs[i] = false;
      }
    }
  }

  // Removes the nodes that lost every consumer they had, repeatedly (header comment, 3).
  void prune() {
    std::vector<bool> had_consumer(nodes.size(), false);
    for (const GraphEdge& edge : graph->edges()) {
      had_consumer[node_index(edge.from.node)] = true;
    }
    for (const GraphPortBinding& binding : graph->outputs()) {
      had_consumer[node_index(binding.node)] = true;
    }
    for (bool changed = true; changed;) {
      changed = false;
      for (std::size_t n = 0; n < nodes.size(); ++n) {
        if (!nodes[n] || !had_consumer[n] || has_consumer(n)) {
          continue;
        }
        nodes[n] = false;
        changed = true;
        const std::string& id = graph->nodes()[n].id;
        for (std::size_t e = 0; e < edges.size(); ++e) {
          edges[e] = edges[e] && graph->edges()[e].to.node != id;
        }
        for (std::size_t i = 0; i < inputs.size(); ++i) {
          inputs[i] = inputs[i] && graph->inputs()[i].node != id;
        }
      }
    }
  }

  bool kept(std::string_view node) const {
    const std::size_t n = node_index(node);
    return n < nodes.size() && nodes[n];
  }

  const GraphRevision* graph;
  std::vector<bool> nodes;
  std::vector<bool> edges;
  std::vector<bool> inputs;
  std::vector<bool> outputs;

  bool has_consumer(std::size_t n) const {
    const std::string& id = graph->nodes()[n].id;
    for (std::size_t e = 0; e < edges.size(); ++e) {
      if (edges[e] && graph->edges()[e].from.node == id) {
        return true;
      }
    }
    for (std::size_t i = 0; i < outputs.size(); ++i) {
      if (outputs[i] && graph->outputs()[i].node == id) {
        return true;
      }
    }
    return false;
  }
};

// One injection being resolved.
struct Planned {
  ReplayInjectionInfo info;
  std::vector<EdgeOptions> target_options;
  std::vector<EdgeOptions> output_options;
  // Traffic class of the first target port.
  TrafficClass traffic = TrafficClass::Data;
};

// Queue options for a replay edge into `target`: those of the first edge or binding it
// replaces, else the defaults of the port.
EdgeOptions target_options(const GraphRevision& graph, const InputPortRef& target,
                           const PortDescriptor& port) {
  for (const GraphEdge& edge : graph.edges()) {
    if (edge.to.node == target.node && edge.to.port == target.port) {
      return edge.options;
    }
  }
  for (const GraphPortBinding& binding : graph.inputs()) {
    if (binding.node == target.node && binding.port == target.port) {
      return binding.options;
    }
  }
  return EdgeOptions::defaults_for(port, port);
}

class Deriver {
 public:
  Deriver(const RecordingInfo& recording, const GraphRevision& graph, const ReplayOptions& options,
          const DeriveSettings& settings)
      : recording_(&recording),
        graph_(&graph),
        options_(&options),
        settings_(&settings),
        label_(settings.label),
        topology_(graph) {}

  Result<ReplayInfo> derive(const NodeFactory& source) {
    std::vector<ReplayInjection> injections = options_->injections;
    if (injections.empty()) {
      FE_ASSIGN_OR_RETURN(injections, default_injections());
    }
    for (const ReplayInjection& injection : injections) {
      FE_RETURN_IF_ERROR(resolve(injection));
    }
    for (const Planned& planned : planned_) {
      for (const InputPortRef& target : planned.info.targets) {
        topology_.cut(target);
      }
    }
    topology_.prune();
    FE_RETURN_IF_ERROR(drop_removed_targets());
    return build(source);
  }

 private:
  // Every channel of the graph's name whose producer is a source present in the graph: one
  // per producer port when a port-level channel (OutputPort / Phase / Run) records it, else
  // one per recorded edge of the port (InputPort / Edge channels each cover one consumer);
  // among equals the highest level, then the latest graph revision, then the lowest ID.
  Result<std::vector<ReplayInjection>> default_injections() const {
    const auto rank = [](const RecordedChannel& c) {
      return std::make_tuple(static_cast<int>(c.level), c.graph_revision);
    };
    const auto per_port = [](const RecordedChannel& c) {
      return c.point_kind != PointKind::InputPort && c.point_kind != PointKind::Edge;
    };
    // By producer port, then by consumer port ("" for port-level channels).
    std::map<std::string, std::map<std::string, const RecordedChannel*>> best;
    for (const RecordedChannel& channel : recording_->channels) {
      if (channel.graph != graph_->name() || !is_source(channel)) {
        continue;
      }
      const std::string consumer =
          per_port(channel) ? std::string() : port_name(channel.to_node, channel.to_port);
      const RecordedChannel*& slot =
          best[port_name(channel.from_node, channel.from_port)][consumer];
      if (slot == nullptr || rank(channel) > rank(*slot)) {
        slot = &channel;
      }
    }
    std::vector<ReplayInjection> injections;
    for (const auto& [producer, consumers] : best) {
      const auto port_level = consumers.find(std::string());
      if (port_level != consumers.end()) {
        injections.push_back(ReplayInjection{port_level->second->id, {}, {}});
        continue;
      }
      for (const auto& entry : consumers) {
        injections.push_back(ReplayInjection{entry.second->id, {}, {}});
      }
    }
    if (injections.empty()) {
      return not_found_error(label_ + ": the recording has no channel from a source of graph '" +
                             graph_->name() + "'; name the channels to inject");
    }
    std::sort(injections.begin(), injections.end(),
              [](const auto& a, const auto& b) { return a.channel < b.channel; });
    return injections;
  }

  bool is_source(const RecordedChannel& channel) const {
    if (starts_with(channel.from_node, kGraphInputPrefix)) {
      const std::string_view name =
          std::string_view(channel.from_node).substr(kGraphInputPrefix.size());
      return std::any_of(graph_->inputs().begin(), graph_->inputs().end(),
                         [name](const GraphPortBinding& binding) { return binding.name == name; });
    }
    const RecordedNode* recorded = recorded_node(*recording_, channel, channel.from_node);
    const GraphNode* node = graph_->find_node(channel.from_node);
    return recorded != nullptr && recorded->inputs.empty() && node != nullptr &&
           node->descriptor.output_index(channel.from_port) != NodeDescriptor::kNoPort;
  }

  Status resolve(const ReplayInjection& injection) {
    const RecordedChannel* channel = recording_->channel(injection.channel);
    if (channel == nullptr) {
      return not_found_error(label_ + ": the recording has no channel " +
                             std::to_string(injection.channel));
    }
    const std::string where = label_ + ": channel " + std::to_string(channel->id) + " (" +
                              port_name(channel->from_node, channel->from_port) + ")";
    if (channel->level < RecordLevel::FullPayload && !options_->allow_partial_packets) {
      return invalid_argument_error(where + " was recorded at level " +
                                    std::string(record_level_name(channel->level)) +
                                    ": its packets lack data; allow partial packets to replay it");
    }
    Planned planned;
    planned.info.channel = channel->id;
    FE_RETURN_IF_ERROR(add_targets(planned, injection, *channel, where));
    const RecordedType type = recorded_type(*recording_, *channel);
    for (const InputPortRef& target : planned.info.targets) {
      const GraphNode* node = graph_->find_node(target.node);
      const PortDescriptor& port =
          node->descriptor.inputs[node->descriptor.input_index(target.port)];
      FE_RETURN_IF_ERROR(check_compatible(label_, *channel, type, target, port,
                                          graph_->find_schema(port.schema_id)));
    }
    planned.info.data_type = type.data_type;
    planned.info.schema_id = type.schema_id;
    planned.info.schema_version = type.schema_version;
    planned_.push_back(std::move(planned));
    return {};
  }

  // The named input port, else where the channel was recorded (header comment, 1).
  Status add_targets(Planned& planned, const ReplayInjection& injection,
                     const RecordedChannel& channel, const std::string& where) {
    if (!injection.node.empty() || !injection.port.empty()) {
      return add_target(planned, {injection.node, injection.port}, where);
    }
    if (channel.point_kind != PointKind::InputPort && channel.point_kind != PointKind::Edge) {
      return add_producer_targets(planned, channel, where);
    }
    if (starts_with(channel.to_node, kGraphOutputPrefix)) {
      return invalid_argument_error(where + " was recorded into graph output '" + channel.to_node +
                                    "'; name an input port to inject it");
    }
    return add_target(planned, {channel.to_node, channel.to_port}, where);
  }

  Status add_target(Planned& planned, const InputPortRef& target, const std::string& where) {
    const GraphNode* node = graph_->find_node(target.node);
    const std::size_t port =
        node != nullptr ? node->descriptor.input_index(target.port) : NodeDescriptor::kNoPort;
    if (port == NodeDescriptor::kNoPort) {
      return not_found_error(where + ": graph '" + graph_->name() + "' has no input port '" +
                             port_name(target.node, target.port) + "'");
    }
    const PortDescriptor& descriptor = node->descriptor.inputs[port];
    if (planned.info.targets.empty()) {
      planned.traffic = descriptor.traffic_class;
    }
    planned.info.targets.push_back(target);
    planned.target_options.push_back(target_options(*graph_, target, descriptor));
    return {};
  }

  // Every consumer of the channel's producer port (or the port a graph input feeds); graph
  // outputs bound to the producer port are bound to the replay source.
  Status add_producer_targets(Planned& planned, const RecordedChannel& channel,
                              const std::string& where) {
    if (starts_with(channel.from_node, kGraphInputPrefix)) {
      const std::string_view name =
          std::string_view(channel.from_node).substr(kGraphInputPrefix.size());
      for (const GraphPortBinding& binding : graph_->inputs()) {
        if (binding.name == name) {
          return add_target(planned, {binding.node, binding.port}, where);
        }
      }
      return not_found_error(where + ": graph '" + graph_->name() + "' has no input '" +
                             std::string(name) + "'");
    }
    const GraphNode* node = graph_->find_node(channel.from_node);
    if (node == nullptr ||
        node->descriptor.output_index(channel.from_port) == NodeDescriptor::kNoPort) {
      return not_found_error(where + ": graph '" + graph_->name() + "' has no output port '" +
                             port_name(channel.from_node, channel.from_port) + "'");
    }
    for (const GraphEdge& edge : graph_->edges()) {
      if (edge.from.node == channel.from_node && edge.from.port == channel.from_port) {
        FE_RETURN_IF_ERROR(add_target(planned, edge.to, where));
        planned.target_options.back() = edge.options;
      }
    }
    for (std::size_t i = 0; i < graph_->outputs().size(); ++i) {
      const GraphPortBinding& binding = graph_->outputs()[i];
      if (binding.node == channel.from_node && binding.port == channel.from_port) {
        topology_.outputs[i] = false;
        planned.info.outputs.push_back(binding.name);
        planned.output_options.push_back(binding.options);
      }
    }
    if (planned.info.targets.empty() && planned.info.outputs.empty()) {
      return invalid_argument_error(where + ": the producer port has no consumer in graph '" +
                                    graph_->name() + "'");
    }
    return {};
  }

  // Targets in nodes the pruning removed (they only fed other injection points) are dropped;
  // an injection left without any target is an error.
  Status drop_removed_targets() {
    for (Planned& planned : planned_) {
      for (std::size_t i = planned.info.targets.size(); i-- > 0;) {
        if (!topology_.kept(planned.info.targets[i].node)) {
          planned.info.targets.erase(planned.info.targets.begin() + static_cast<std::ptrdiff_t>(i));
          planned.target_options.erase(planned.target_options.begin() +
                                       static_cast<std::ptrdiff_t>(i));
        }
      }
      if (planned.info.targets.empty() && planned.info.outputs.empty()) {
        return invalid_argument_error(label_ + ": channel " + std::to_string(planned.info.channel) +
                                      " has no target left: its target nodes only feed other "
                                      "injection points");
      }
    }
    return {};
  }

  // The replay source's descriptor: one output port per injection.
  NodeDescriptor source_descriptor() {
    NodeDescriptor descriptor;
    descriptor.type_id = std::string(settings_->source_type);
    descriptor.display_name = std::string(settings_->display_name);
    descriptor.version = {1, 0, 0};
    descriptor.implementation_version = "fe_recording";
    // The controller emits through the deferred activation (one packet per activation).
    descriptor.concurrency = Concurrency::external_async(1);
    descriptor.repeatable = false;
    for (Planned& planned : planned_) {
      std::string id = "c" + std::to_string(planned.info.channel);
      for (std::size_t n = 2; descriptor.output_index(id) != NodeDescriptor::kNoPort; ++n) {
        id = "c" + std::to_string(planned.info.channel) + "-" + std::to_string(n);
      }
      planned.info.port = id;
      PortDescriptor port = PortDescriptor::of(id, planned.info.data_type);
      port.schema_id = planned.info.schema_id;
      port.schema_version = planned.info.schema_version;
      port.traffic_class = planned.traffic;
      if (!planned.info.targets.empty()) {
        // An unknown recorded type takes the target's, so the builder's check passes.
        const GraphNode* node = graph_->find_node(planned.info.targets.front().node);
        const PortDescriptor& target =
            node->descriptor
                .inputs[node->descriptor.input_index(planned.info.targets.front().port)];
        if (port.data_type == kAnyDataType) {
          port.data_type = target.data_type;
        }
        if (port.schema_id == 0) {
          port.schema_id = target.schema_id;
          port.schema_version = target.schema_version;
        }
      }
      descriptor.outputs.push_back(std::move(port));
    }
    return descriptor;
  }

  std::string source_id() const {
    std::string id(settings_->source_id);
    for (std::size_t n = 2; graph_->find_node(id) != nullptr; ++n) {
      id = std::string(settings_->source_id) + "-" + std::to_string(n);
    }
    return id;
  }

  Result<ReplayInfo> build(const NodeFactory& source) {
    Pieces info;
    info.source_node = source_id();
    NodeRegistry registry;
    // The rebuilt graph's edges are checked against the schemas of the replayed graph.
    for (const SchemaInfo& schema : graph_->schemas()) {
      FE_RETURN_IF_ERROR(registry.schemas().register_schema(schema));
    }
    FE_RETURN_IF_ERROR(registry.register_node(source_descriptor(), source));
    GraphBuilder builder(graph_->name(), registry);
    builder.add_node(info.source_node, std::string(settings_->source_type), source_options());
    FE_RETURN_IF_ERROR(add_nodes(registry, builder, info));
    add_connections(builder, info);
    builder.set_matcher_budget(graph_->matcher_budget());
    Result<GraphRevision> built = builder.build();
    if (!built.ok()) {
      return Status{built.status().code(), label_ + ": " + built.status().message()};
    }
    return ReplayInfo{std::move(built).value(),      std::move(info.source_node),
                      std::move(info.injections),    std::move(info.removed_nodes),
                      std::move(info.stubbed_nodes), recording_->truncated};
  }

  // ReplayInfo without the graph, which exists only once built.
  struct Pieces {
    std::string source_node;
    std::vector<ReplayInjectionInfo> injections;
    std::vector<std::string> removed_nodes;
    std::vector<std::string> stubbed_nodes;
  };

  // The kept nodes, with their types (or side-effect stubs) registered in `registry`.
  Status add_nodes(NodeRegistry& registry, GraphBuilder& builder, Pieces& info) const {
    const ::fe::detail::GraphData& data = ::fe::detail::GraphAccess::data(*graph_);
    for (std::size_t n = 0; n < data.nodes.size(); ++n) {
      const GraphNode& node = data.nodes[n];
      if (!topology_.nodes[n]) {
        info.removed_nodes.push_back(node.id);
        continue;
      }
      const SideEffect effect = node.descriptor.side_effect;
      const bool stub = effect != SideEffect::None && !options_->allow_side_effects;
      if (stub) {
        info.stubbed_nodes.push_back(node.id);
      }
      NodeOptions options = node.options;
      if (settings_->domain != nullptr) {
        options.domain = *settings_->domain;
      }
      builder.add_node(node.id, node.type_id, options);
      if (registry.contains(node.type_id)) {
        continue;
      }
      NodeFactory factory = data.factories[n];
      if (stub) {
        const bool is_source = node.descriptor.inputs.empty();
        factory = [effect, is_source, label = label_] {
          return std::unique_ptr<Node>(new SideEffectStub(effect, is_source, label));
        };
      }
      const Status registered = registry.register_node(node.descriptor, std::move(factory));
      if (!registered.ok()) {
        return {registered.code(), label_ + ": node '" + node.id + "': " + registered.message()};
      }
    }
    return {};
  }

  // The kept edges and bindings, and the replay source's edges and graph outputs.
  void add_connections(GraphBuilder& builder, Pieces& info) const {
    const ::fe::detail::GraphData& data = ::fe::detail::GraphAccess::data(*graph_);
    for (std::size_t e = 0; e < data.edges.size(); ++e) {
      if (topology_.edges[e]) {
        builder.connect(data.edges[e].from, data.edges[e].to, data.edges[e].options);
      }
    }
    for (std::size_t i = 0; i < data.inputs.size(); ++i) {
      if (topology_.inputs[i]) {
        const GraphPortBinding& binding = data.inputs[i];
        builder.add_input(binding.name, {binding.node, binding.port}, binding.options);
      }
    }
    for (std::size_t i = 0; i < data.outputs.size(); ++i) {
      if (topology_.outputs[i] && topology_.kept(data.outputs[i].node)) {
        const GraphPortBinding& binding = data.outputs[i];
        builder.add_output(binding.name, {binding.node, binding.port}, binding.options);
      }
    }
    info.injections.reserve(planned_.size());
    for (const Planned& planned : planned_) {
      for (std::size_t t = 0; t < planned.info.targets.size(); ++t) {
        builder.connect({info.source_node, planned.info.port}, planned.info.targets[t],
                        planned.target_options[t]);
      }
      for (std::size_t o = 0; o < planned.info.outputs.size(); ++o) {
        builder.add_output(planned.info.outputs[o], {info.source_node, planned.info.port},
                           planned.output_options[o]);
      }
      info.injections.push_back(planned.info);
    }
  }

  // The source node's options: on the settings' domain, if any.
  NodeOptions source_options() const {
    NodeOptions options;
    if (settings_->domain != nullptr) {
      options.domain = *settings_->domain;
    }
    return options;
  }

  const RecordingInfo* recording_;
  const GraphRevision* graph_;
  const ReplayOptions* options_;
  const DeriveSettings* settings_;
  std::string label_;
  Topology topology_;
  std::vector<Planned> planned_;
};

}  // namespace

Result<ReplayInfo> derive_replay_graph(const RecordingInfo& recording, const GraphRevision& graph,
                                       const ReplayOptions& options, const NodeFactory& source,
                                       const DeriveSettings& settings) {
  return Deriver(recording, graph, options, settings).derive(source);
}

}  // namespace fe::recording::detail
