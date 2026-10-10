// Derivation of the replayed graph (flowengine/recording/replay.h, docs/replay.md):
// resolution of the injections against the recording and the graph, compatibility checks,
// removal of the replaced upstream subgraph, the replay source and side-effect stubs.
#pragma once

#include <string_view>

#include "flowengine/graph.h"
#include "flowengine/node_registry.h"
#include "flowengine/recording/reader.h"
#include "flowengine/recording/replay.h"
#include "flowengine/status.h"

namespace fe::recording::detail {

inline constexpr std::string_view kReplaySourceType = "fe.replay.source";
inline constexpr std::string_view kReplaySourceId = "fe-replay";

// The replayed graph and how it was formed. Output port i of the replay source belongs to
// info.injections[i]. `source` creates the replay source node.
Result<ReplayInfo> derive_replay_graph(const RecordingInfo& recording, const GraphRevision& graph,
                                       const ReplayOptions& options, const NodeFactory& source);

}  // namespace fe::recording::detail
