// Reference node types (optional target fe_reference_nodes, not part of fe_core): small,
// deterministic nodes for examples, platform smoke tests and the flowengine CLI.
//
//   fe.ref.counter_source  source; emits `count` packets: sequence i, event time i ms,
//                          metadata "value" = start + i * step, optionally a payload of
//                          `payload_bytes` bytes; output "out". Its payload pool holds
//                          at most 4096 buffers: a run that keeps more of its payloads
//                          alive downstream at once fails (ResourceExhausted).
//   fe.ref.passthrough     forwards every packet unchanged (shared, zero copy); "in" -> "out".
//   fe.ref.fanout          forwards every packet to both outputs (one shared packet);
//                          "in" -> "a", "b".
//   fe.ref.merge           forwards packets of either input as they arrive (Input Group
//                          "inputs", AnyInput, both ports optional); "a", "b" -> "out".
//   fe.ref.add             pairs the oldest packet of each input (ZipByOrder) and emits a
//                          packet whose "value" is the sum of both; "a", "b" -> "out".
//   fe.ref.null_sink       counts and discards packets; "in" (fan-in Merge).
//   fe.ref.file_sink       writes one JSON line per packet (sequence, event time, metadata,
//                          payload size) to the file `path`, truncated when a run starts;
//                          "in" (fan-in Merge). Declares may_block and a ProductionSink
//                          side effect (replay stubs it unless side effects are allowed).
//
// Registration is explicit (register_all) rather than through FE_REGISTER_NODE, whose
// static registrars a linker drops from static libraries unless something references them.
#pragma once

#include <string_view>

#include "flowengine/node_registry.h"
#include "flowengine/status.h"

namespace fe::reference_nodes {

inline constexpr std::string_view kCounterSource = "fe.ref.counter_source";
inline constexpr std::string_view kPassthrough = "fe.ref.passthrough";
inline constexpr std::string_view kFanout = "fe.ref.fanout";
inline constexpr std::string_view kMerge = "fe.ref.merge";
inline constexpr std::string_view kAdd = "fe.ref.add";
inline constexpr std::string_view kNullSink = "fe.ref.null_sink";
inline constexpr std::string_view kFileSink = "fe.ref.file_sink";

// Metadata key of the integer value counter_source emits and add sums.
inline constexpr std::string_view kValueKey = "value";

// Registers every reference node type in `registry`; AlreadyExists when one of them is
// already registered (types registered before the failure stay registered).
Status register_all(NodeRegistry& registry);

}  // namespace fe::reference_nodes
