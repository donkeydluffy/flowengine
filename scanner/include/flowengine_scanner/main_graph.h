// The Main graph of the scan (design §2.2), as far as P3 builds it:
//
//   source ──frames──┬─► extract_left ──┐
//                    ├─► extract_right ─┼─► laser_recon ──points3d──┐
//                    └─► detect ────────┴─► marker_recon ─markers3d─┴─► tracking ─► "posed_frame"
//
// Every edge is Block with MainGraphOptions::edge_capacity packets: frames are never dropped on
// an edge. Under load they are dropped in the source (scan.frame_replay's ring; a camera
// node's ring later). Back-pressure bounds queue depth, not time, so a branch that stalls for
// longer than an Input Group timeout (500 ms in laser_recon and tracking) also drops that
// frame there; input_group_metrics() counts it.
// Preview and fragment fusion (P4, P5) are not part of it yet.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "flowengine/config.h"
#include "flowengine/graph.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"

#include "flowengine_scanner/nodes.h"

namespace fe::scanner {

// Node IDs and the graph output.
inline constexpr std::string_view kMainSourceNode = "source";
inline constexpr std::string_view kMainExtractLeftNode = "extract_left";
inline constexpr std::string_view kMainExtractRightNode = "extract_right";
inline constexpr std::string_view kMainDetectNode = "detect";
inline constexpr std::string_view kMainLaserReconNode = "laser_recon";
inline constexpr std::string_view kMainMarkerReconNode = "marker_recon";
inline constexpr std::string_view kMainTrackingNode = "tracking";
inline constexpr std::string_view kPosedFrameOutput = "posed_frame";

struct MainGraphOptions {
  std::string name = "scan_main";
  // A source with one output "frames" (kFramesDataType) and its parameters, e.g.
  // scan.frame_replay with "directory", or scan.sim_source.
  std::string source_type = std::string(kFrameReplayType);
  ParamSet source_config;
  // "workers" of the three recognition nodes. 2 measured best in the whole graph on an M1
  // (8 cores): 180 fps with p95 latency 8.4 ms; 3 gives the same rate with a longer tail and
  // 0 tops out at 120 fps (scanner/README.md).
  std::int64_t workers = 2;
  // "calibration_path" of the reconstruction nodes (empty: a bound "calibration" artifact).
  std::string calibration_path;
  // Parameters of scan.tracking.
  ParamSet tracking_config;
  // Capacity of every edge and of the graph output binding (packets, >= 1).
  std::size_t edge_capacity = 2;
};

// Builds the graph against `registry` (where register_all() registered the scanner nodes).
Result<GraphRevision> build_main_graph(const NodeRegistry& registry,
                                       const MainGraphOptions& options);

}  // namespace fe::scanner
