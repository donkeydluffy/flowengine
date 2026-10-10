// Node Test Harness (PRD §16.3, FR-DEBUG-001): runs one node type in isolation, with
// constructed inputs, configuration and state, and compares its outputs with expected
// packets. For node authors' unit tests; it does not depend on a test framework (results
// are Status values).
//
//   fe::NodeTestHarness harness(MyNode::descriptor(), [] { return std::make_unique<MyNode>(); });
//   fe::NodeTestCase test;
//   test.options.config.set("gain", 2.0);
//   test.inputs["in"] = {packet_a, packet_b};
//   test.state = {{0, "count", blob}};       // restored into initialize_state()
//   test.restore_state = true;
//   fe::Result<fe::NodeTestResult> result = harness.run(test);
//   fe::Status same = fe::expect_packets(result->output("out"), {expected_a, expected_b});
//
// The node runs inside a real engine, as the only node of a graph that binds every input
// port to a graph input and every output port to a graph output (both named after the
// port), in a SingleShot run: the same lifecycle (Configure..Stop), Input Group matching,
// concurrency model, configuration resolution and state restore as in any graph. Each
// run() creates a fresh engine and node instance.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

namespace fe {

// Node ID of the node under test (log context, NodeMetrics::id).
inline constexpr std::string_view kNodeTestNodeId = "node";

struct NodeTestCase {
  // The instance's options: Graph-layer parameter values (config), free-form params, Input
  // Group selections, execution domain, timeouts.
  NodeOptions options;
  // Deployment and Run Config layers of the node's declared parameters (flowengine/config.h).
  ParamSet deployment;
  ParamSet run_config;
  // Packets per input port ID, fed in order, then End-of-Stream. Ports without an entry only
  // receive End-of-Stream.
  std::map<std::string, std::vector<Packet>, std::less<>> inputs;
  // When set, the node starts from `state` as if restored from a checkpoint:
  // InitializeStateContext::restoring() is true and records() holds the records (after the
  // type's migrators when `state_schema_version` is older than the type's). Otherwise the
  // node starts fresh.
  bool restore_state = false;
  StateRecords state;
  // Version the records were written with; 0 = the type's NodeDescriptor::state_schema_version.
  std::uint32_t state_schema_version = 0;
  // Bound on packets collected per output port (>= 1); exceeding it fails the run.
  std::size_t max_output_packets = 4096;
};

struct NodeTestResult {
  // Packets per output port ID, in emission order (every output port has an entry).
  std::map<std::string, std::vector<PacketRef>, std::less<>> outputs;
  RunStats stats;
  // The node's metrics after the run (activations, inputs, outputs, latency).
  NodeMetrics metrics;

  // The packets of output port `port` (empty for an unknown port).
  const std::vector<PacketRef>& output(std::string_view port) const;
};

class NodeTestHarness {
 public:
  // Tests the node type `descriptor` created by `factory`. `engine` configures the engine of
  // every run (execution domains the options name, hooks).
  NodeTestHarness(NodeDescriptor descriptor, NodeFactory factory, EngineOptions engine = {});
  // A type registered in `registry` (NotFound when it is not).
  static Result<NodeTestHarness> of(const NodeRegistry& registry, std::string_view type_id,
                                    EngineOptions engine = {});

  const NodeDescriptor& descriptor() const noexcept { return descriptor_; }

  // Runs the node once on `test`. Fails with the graph builder's status for a bad test case
  // (an input port that does not exist is NotFound; invalid options or parameter values),
  // the engine's or the node's lifecycle status (instantiation, state restore), or the first
  // error of the run (the node's process()/flush() failure prefixed with its ID, a timeout,
  // ResourceExhausted beyond max_output_packets).
  Result<NodeTestResult> run(const NodeTestCase& test) const;

 private:
  NodeDescriptor descriptor_;
  NodeFactory factory_;
  EngineOptions engine_;
};

// Compares `actual` with `expected` packet by packet (packet_hash(): header content,
// metadata and payload bytes, not the identity the engine stamps). OK when they are equal;
// otherwise FailedPrecondition naming the first difference (count, index and field).
Status expect_packets(const std::vector<PacketRef>& actual, const std::vector<Packet>& expected);

}  // namespace fe
