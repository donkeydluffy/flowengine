// The Main graph of the scan (design §2.2), as far as P4 builds it:
//
//   source ──frames──┬─► extract_left ──┐
//                    ├─► extract_right ─┼─► laser_recon ──points3d──┐
//                    └─► detect ────────┴─► marker_recon ─markers3d─┴─► tracking ─┬─► "posed_frame"
//                                                                                └─► preview_fusion
//                                                                                ─► "preview"
//
// Every edge up to tracking, and the "posed_frame" output, is Block with
// MainGraphOptions::edge_capacity packets: frames are never dropped on those edges. Under load
// they are dropped in the source (scan.frame_replay's ring; a camera node's ring later).
// Back-pressure bounds queue depth, not time, so a branch that stalls for longer than an
// Input Group timeout (500 ms in laser_recon and tracking) also drops that frame there;
// input_group_metrics() counts it.
//
// The preview branch may degrade (design §2.3): tracking -> preview_fusion is DropOldest with
// edge_capacity packets (EdgeMetrics::dropped counts the frames it skips), and the "preview"
// output is Coalesce with one packet and preview_delta_coalesce(): while the consumer
// (RunOptions::on_output) is busy, new deltas merge into the queued one, so no block is lost.
// One packet, because a Coalesce queue holding two packets drops the older one when the
// merged one would exceed max_bytes. A control packet queued behind a delta (a watermark or a
// barrier; the scanner nodes emit neither) would also make the next delta drop the older one.
// Fragment fusion (P5) is not part of it yet.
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
inline constexpr std::string_view kMainPreviewFusionNode = "preview_fusion";
inline constexpr std::string_view kPosedFrameOutput = "posed_frame";
inline constexpr std::string_view kPreviewOutput = "preview";

struct MainGraphOptions {
  std::string name = "scan_main";
  // A source with one output "frames" (kFramesDataType) and its parameters, e.g.
  // scan.frame_replay with "directory", or scan.sim_source.
  std::string source_type = std::string(kFrameReplayType);
  ParamSet source_config;
  // "workers" of the three recognition nodes. With preview_fusion in the graph, 3 is the only
  // setting that held 180 fps without source drops in repeated runs on an M1 (8 cores); 2
  // dropped 0.5-2.5 % of frames and 0 tops out at 120 fps (scanner/README.md).
  std::int64_t workers = 3;
  // "calibration_path" of the reconstruction nodes (empty: a bound "calibration" artifact).
  std::string calibration_path;
  // Parameters of scan.tracking.
  ParamSet tracking_config;
  // Parameters of scan.preview_fusion (voxel_mm: max(0.5, output point spacing)).
  ParamSet preview_config;
  // Capacity of every edge and of the "posed_frame" output binding (packets, >= 1); the
  // "preview" output always holds one (merged) packet.
  std::size_t edge_capacity = 2;
};

// Builds the graph against `registry` (where register_all() registered the scanner nodes).
Result<GraphRevision> build_main_graph(const NodeRegistry& registry,
                                       const MainGraphOptions& options);

}  // namespace fe::scanner
