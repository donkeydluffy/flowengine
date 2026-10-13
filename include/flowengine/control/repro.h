// Minimal repro bundles (PRD §16.3 FR-DEBUG-007; docs/recording-format.md "Repro bundles"):
// a self-contained directory that replays one problem packet, with the upstream data its node
// needed, into the Node Test Harness (flowengine/node_test_harness.h).
//
//   <bundle>/repro.json   the harness script: node, its type and version, its Deployment and
//                         Run Config layers, which recorded channel feeds each input port, the
//                         problem packet and the failure to reproduce
//   <bundle>/graph.json   the minimal subgraph: the node alone, its input ports bound to graph
//                         inputs and its output ports to graph outputs named after the ports,
//                         with its Graph-layer options (strings redacted, see below)
//   <bundle>/recording/   a recording subset (docs/recording-format.md): the packets of the
//                         node's input channels that the run needs, at their recorded level
//
// Part of fe_control (it needs fe_text for the documents and fe_recording for the subset);
// without fe_recording both functions fail with Unimplemented.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include "flowengine/config.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

namespace fe::control {

// Bundle script kind and version (repro.json "kind" and "schemaVersion").
inline constexpr std::string_view kReproKind = "flowengine.repro";
inline constexpr std::int64_t kReproSchemaVersion = 1;

// Which recorded packet a bundle reproduces and how much context it keeps.
struct ReproRequest {
  // The problem packet: the first recorded packet into the node whose header packet_id is
  // `packet_id` (0 = any) and, when set, whose header sequence is `sequence`; at least one
  // of the two is given.
  std::uint64_t packet_id = 0;
  std::optional<std::uint64_t> sequence;
  // The node that failed on it; empty = the only node the packet was recorded going into.
  std::string node;
  // Packets kept per input port before the problem packet (the most recent ones).
  std::size_t history = 1024;
  // Packets kept after it on the node's other input ports (join partners still to come).
  std::size_t lookahead = 16;
  // Channels recorded below FullPayload (packets without their payloads) are refused unless
  // set, as for replay (ReplayOptions::allow_partial_packets).
  bool allow_partial_packets = false;
  // The failure to reproduce. Unset: the first error event of the recording's timeline that
  // names the node, else success (OK).
  std::optional<Status> expected;
  // Deployment and Run Config layers (DeploymentProfile::params, RunConfig params): the
  // bundle keeps the node's entries (NodeTestCase::deployment, ::run_config).
  ConfigOverlay deployment;
  ConfigOverlay run_config;
};

struct ReproBundleInfo {
  std::string directory;
  std::string node;
  std::string type_id;
  // The problem packet's header, the input port it entered and its recording sequence.
  PacketHeader packet;
  std::string port;
  std::uint64_t entry_sequence = 0;
  // Packets written per input port.
  std::map<std::string, std::size_t, std::less<>> inputs;
  Status expected;
};

// Replaces secrets in a string (ControlPlane::redact()); applied to every string of
// graph.json and repro.json besides the credential-named members (docs/control-api.md
// "Redaction").
using Redactor = std::function<std::string(std::string_view)>;

// Writes a bundle of `recording` (a directory or segment file) into `directory`, which must
// not exist yet. `graph` is the revision the recording was made with (or one with the same
// node and ports). NotFound when no recorded packet matches or the node is unknown,
// InvalidArgument for a bad request, a node the packet did not enter, several candidate
// nodes, or a partial channel; the reader's and the file system's errors.
Result<ReproBundleInfo> create_repro_bundle(const std::string& recording,
                                            const GraphRevision& graph, const ReproRequest& request,
                                            const std::string& directory,
                                            const Redactor& redact = {});

struct ReproRunResult {
  std::string node;
  std::string type_id;
  // How the node ended in the harness, and what the bundle expects.
  Status status;
  Status expected;
  // Same status code, and the expected message (after its "node '<id>' (type <t>) " prefix)
  // found in the actual one (after its own prefix).
  bool reproduced = false;
  // Packets fed per input port and emitted per output port.
  std::map<std::string, std::size_t, std::less<>> inputs;
  std::map<std::string, std::size_t, std::less<>> outputs;
};

// Runs a bundle in the Node Test Harness: the node type comes from `registry`, its options
// from graph.json, its inputs from the recording subset. The node's own failure is a result
// (ReproRunResult::status), not an error; errors are a bundle that cannot be read or a type
// `registry` lacks (NotFound).
Result<ReproRunResult> run_repro_bundle(const std::string& directory, const NodeRegistry& registry,
                                        EngineOptions engine = {});

}  // namespace fe::control
