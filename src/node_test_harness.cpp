#include "flowengine/node_test_harness.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

#include "internal/state_services.h"

namespace fe {

namespace {

constexpr std::string_view kGraphName = "node-test";
constexpr std::string_view kCheckpoint = "node-test/checkpoint";

// Graph output edges: lossless (Block, whatever the port's traffic class) and as deep as the
// collection bound, so a node emitting many packets in one activation is not throttled.
EdgeOptions output_edge(std::size_t max_packets) {
  EdgeOptions options = EdgeOptions::with_policy(QueueFullPolicy::Block, max_packets);
  options.max_staged_packets = max_packets;
  return options;
}

// Writes `records` as a checkpoint of the single node (the format InstanceOptions::
// restore_from reads) into `store`.
Status write_state(StateStore& store, const NodeDescriptor& descriptor, const NodeTestCase& test) {
  detail::Manifest manifest;
  manifest.info.name = "node-test";
  manifest.info.location = std::string(kCheckpoint);
  manifest.info.graph = std::string(kGraphName);
  detail::ManifestNode node;
  node.info.node = std::string(kNodeTestNodeId);
  node.info.type_id = descriptor.type_id;
  node.info.version = descriptor.version;
  node.info.implementation_version = descriptor.implementation_version;
  node.info.state = descriptor.state;
  node.info.state_schema_version = test.state_schema_version != 0
                                       ? test.state_schema_version
                                       : descriptor.state_schema_version;
  node.info.recovery = descriptor.recovery;
  node.info.records = test.state.size();
  for (std::size_t i = 0; i < test.state.size(); ++i) {
    const StateRecord& record = test.state[i];
    std::string key = std::string(kCheckpoint) + "/record-" + std::to_string(i);
    FE_RETURN_IF_ERROR(store.write(key, record.data));
    node.records.push_back(detail::RecordKey{record.stream_key, record.name, std::move(key)});
  }
  manifest.info.nodes.push_back(node.info);
  manifest.nodes.push_back(std::move(node));
  return store.write(std::string(kCheckpoint) + "/manifest", detail::encode_manifest(manifest));
}

std::string describe_value(const MetadataValue& value) {
  if (const auto* b = std::get_if<bool>(&value)) {
    return *b ? "true" : "false";
  }
  if (const auto* i = std::get_if<std::int64_t>(&value)) {
    return std::to_string(*i);
  }
  if (const auto* d = std::get_if<double>(&value)) {
    return std::to_string(*d);
  }
  return "\"" + std::get<std::string>(value) + "\"";
}

// The first field in which `actual` differs from `expected`, for the comparison message.
std::string first_difference(const Packet& actual, const Packet& expected) {
  const PacketHeader& a = actual.header();
  const PacketHeader& e = expected.header();
  const auto field = [](std::string_view name, auto got, auto want) {
    return std::string(name) + " " + std::to_string(got) + ", expected " + std::to_string(want);
  };
  if (a.sequence != e.sequence) {
    return field("sequence", a.sequence, e.sequence);
  }
  if (a.stream_key != e.stream_key) {
    return field("stream_key", a.stream_key, e.stream_key);
  }
  if (a.event_time_ns != e.event_time_ns) {
    return field("event_time_ns", a.event_time_ns, e.event_time_ns);
  }
  if (a.schema_id != e.schema_id || a.schema_version != e.schema_version) {
    return "schema " + std::to_string(a.schema_id) + "v" + std::to_string(a.schema_version) +
           ", expected " + std::to_string(e.schema_id) + "v" + std::to_string(e.schema_version);
  }
  const auto& got = actual.metadata().entries();
  const auto& want = expected.metadata().entries();
  for (std::size_t i = 0; i < got.size() || i < want.size(); ++i) {
    if (i >= got.size()) {
      return "metadata '" + want[i].first + "' missing";
    }
    if (i >= want.size()) {
      return "unexpected metadata '" + got[i].first + "'";
    }
    if (got[i] != want[i]) {
      return "metadata '" + got[i].first + "' = " + describe_value(got[i].second) +
             ", expected '" + want[i].first + "' = " + describe_value(want[i].second);
    }
  }
  if (actual.payload_count() != expected.payload_count()) {
    return field("payload count", actual.payload_count(), expected.payload_count());
  }
  for (std::size_t i = 0; i < actual.payload_count(); ++i) {
    if (actual.payload(i).length() != expected.payload(i).length()) {
      return field("payload " + std::to_string(i) + " length", actual.payload(i).length(),
                   expected.payload(i).length());
    }
  }
  return "payload bytes or flags differ";
}

}  // namespace

const std::vector<PacketRef>& NodeTestResult::output(std::string_view port) const {
  static const std::vector<PacketRef> kNone;
  const auto it = outputs.find(port);
  return it != outputs.end() ? it->second : kNone;
}

NodeTestHarness::NodeTestHarness(NodeDescriptor descriptor, NodeFactory factory,
                                 EngineOptions engine)
    : descriptor_(std::move(descriptor)), factory_(std::move(factory)), engine_(std::move(engine)) {}

Result<NodeTestHarness> NodeTestHarness::of(const NodeRegistry& registry, std::string_view type_id,
                                            EngineOptions engine) {
  FE_ASSIGN_OR_RETURN(NodeDescriptor descriptor, registry.descriptor(type_id));
  FE_ASSIGN_OR_RETURN(NodeFactory factory, registry.factory(type_id));
  return NodeTestHarness(std::move(descriptor), std::move(factory), std::move(engine));
}

Result<NodeTestResult> NodeTestHarness::run(const NodeTestCase& test) const {
  if (test.max_output_packets == 0) {
    return invalid_argument_error("node test: max_output_packets must be at least 1");
  }
  NodeRegistry registry;
  FE_RETURN_IF_ERROR(registry.register_node(descriptor_, factory_));
  const std::string id(kNodeTestNodeId);
  GraphBuilder builder(std::string(kGraphName), registry);
  builder.add_node(id, descriptor_.type_id, test.options);
  for (const PortDescriptor& port : descriptor_.inputs) {
    builder.add_input(port.id, {id, port.id});
  }
  for (const PortDescriptor& port : descriptor_.outputs) {
    builder.add_output(port.id, {id, port.id}, output_edge(test.max_output_packets));
  }
  SingleShotRequest request;
  request.max_output_packets = test.max_output_packets;
  for (const auto& [port, packets] : test.inputs) {
    if (descriptor_.input_index(port) == NodeDescriptor::kNoPort) {
      return not_found_error("node test: type '" + descriptor_.type_id + "' has no input port '" +
                             port + "'");
    }
    request.inputs[port] = packets;
  }
  FE_ASSIGN_OR_RETURN(const GraphRevision graph, builder.build());

  InstanceOptions instance;
  if (!test.deployment.empty()) {
    instance.deployment.params[id] = test.deployment;
  }
  if (!test.run_config.empty()) {
    instance.run_config[id] = test.run_config;
  }
  if (test.restore_state) {
    instance.state_store = make_memory_state_store();
    FE_RETURN_IF_ERROR(write_state(*instance.state_store, descriptor_, test));
    instance.restore_from = std::string(kCheckpoint);
  }
  FE_ASSIGN_OR_RETURN(std::unique_ptr<Engine> engine, Engine::create(engine_));
  FE_ASSIGN_OR_RETURN(std::unique_ptr<GraphInstance> node,
                      engine->instantiate(graph, std::move(instance)));
  FE_ASSIGN_OR_RETURN(SingleShotResult run, node->run_single_shot(std::move(request)));
  NodeTestResult result;
  for (const PortDescriptor& port : descriptor_.outputs) {
    result.outputs[port.id] = std::move(run.outputs[port.id]);
  }
  result.stats = run.stats;
  std::vector<NodeMetrics> metrics = node->node_metrics();
  if (!metrics.empty()) {
    result.metrics = std::move(metrics.front());
  }
  return result;
}

Status expect_packets(const std::vector<PacketRef>& actual, const std::vector<Packet>& expected) {
  for (std::size_t i = 0; i < actual.size() && i < expected.size(); ++i) {
    if (actual[i] == nullptr) {
      return failed_precondition_error("packet " + std::to_string(i) + " is null");
    }
    if (packet_hash(*actual[i]) != packet_hash(expected[i])) {
      return failed_precondition_error("packet " + std::to_string(i) + ": " +
                                       first_difference(*actual[i], expected[i]));
    }
  }
  if (actual.size() != expected.size()) {
    return failed_precondition_error(std::to_string(actual.size()) + " packets, expected " +
                                     std::to_string(expected.size()));
  }
  return {};
}

}  // namespace fe
