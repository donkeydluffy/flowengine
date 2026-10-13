// Derivation of the replayed graph (flowengine/recording/replay.h, docs/replay.md):
// resolution of the injections against the recording and the graph, compatibility checks,
// removal of the replaced upstream subgraph, the replay source and side-effect stubs.
#pragma once

#include <string>
#include <string_view>

#include "flowengine/graph.h"
#include "flowengine/node_registry.h"
#include "flowengine/recording/reader.h"
#include "flowengine/recording/replay.h"
#include "flowengine/status.h"

namespace fe::recording::detail {

inline constexpr std::string_view kReplaySourceType = "fe.replay.source";
inline constexpr std::string_view kReplaySourceId = "fe-replay";

// What a derivation is for: the replay (defaults) or another feed of recorded-like channels
// (the shadow run, recording/shadow.cpp).
struct DeriveSettings {
  // Type, ID (made unique within the graph) and display name of the source node.
  std::string_view source_type = kReplaySourceType;
  std::string_view source_id = kReplaySourceId;
  std::string_view display_name = "Replay";
  // Prefix of error messages and of what the side-effect stubs log and refuse with.
  std::string_view label = "replay";
  // Set: every kept node runs on this execution domain (NodeOptions::domain).
  const std::string* domain = nullptr;
};

// The replayed graph and how it was formed. Output port i of the replay source belongs to
// info.injections[i]. `source` creates the replay source node.
Result<ReplayInfo> derive_replay_graph(const RecordingInfo& recording, const GraphRevision& graph,
                                       const ReplayOptions& options, const NodeFactory& source,
                                       const DeriveSettings& settings = {});

}  // namespace fe::recording::detail
