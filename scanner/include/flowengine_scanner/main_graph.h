// The Main graph of the scan (design §2.2):
//
//   source ──frames──┬─► extract_left ──┐
//                    ├─► extract_right ─┼─► laser_recon ──points3d──┐
//                    └─► detect ────────┴─► marker_recon ─markers3d─┴─► tracking ─┬─► "posed_frame"
//                                                                                ├─► preview_fusion
//                                                                                │   ─► "preview"
//                                                                                └─►
//                                                                                fragment_fusion
//                                                                                    ─►
//                                                                                    fragment_store
//
// Every edge up to tracking, the "posed_frame" output and the fragment branch
// (MainGraphOptions::fragments) are Block with MainGraphOptions::edge_capacity packets: frames
// are never dropped on those edges. Under load they are dropped in the source
// (scan.frame_replay's ring; a camera node's ring later). Back-pressure bounds queue depth,
// not time, so a branch that stalls for longer than an Input Group timeout (500 ms in
// laser_recon and tracking) also drops that frame there; input_group_metrics() counts it.
//
// The preview branch may degrade (design §2.3): tracking -> preview_fusion is DropOldest with
// edge_capacity packets (EdgeMetrics::dropped counts the frames it skips), and the "preview"
// output is Coalesce with one packet and preview_delta_coalesce(): while the consumer
// (RunOptions::on_output) is busy, new deltas merge into the queued one, so no block is lost.
// One packet, because a Coalesce queue holding two packets drops the older one when the
// merged one would exceed max_bytes. A control packet queued behind a delta (a watermark or a
// barrier; the scanner nodes emit neither) would also make the next delta drop the older one.
//
// MainGraphOptions::outputs = false leaves out both graph outputs (preview_fusion's deltas
// then go nowhere): a Run Plan phase has no output callback, and an output without one
// collects every packet until PhaseOptions::max_output_packets fails the phase, so the
// laser_scan plan (flowengine_scanner/scan_plan.h) builds the graph without them.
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
inline constexpr std::string_view kMainFragmentFusionNode = "fragment_fusion";
inline constexpr std::string_view kMainFragmentStoreNode = "fragment_store";
inline constexpr std::string_view kPosedFrameOutput = "posed_frame";
inline constexpr std::string_view kPreviewOutput = "preview";

struct MainGraphOptions {
  std::string name = "scan_main";
  // A source with one output "frames" (kFramesDataType) and its parameters, e.g.
  // scan.frame_replay with "directory", or scan.sim_source.
  std::string source_type = std::string(kFrameReplayType);
  ParamSet source_config;
  // "workers" of the three recognition nodes, which share one task pool ("pool", named per
  // build_main_graph() call; instances of the returned revision share it). With private pools,
  // 3 was the only setting that held 180 fps without source drops in repeated runs on an M1
  // (8 cores); 0 tops out at 120 fps. Shared, 2 and 3 both hold 180 fps on that machine and
  // drop fewer frames under CPU saturation than 3 private (scanner/README.md, Timing).
  std::int64_t workers = 3;
  // "calibration_path" of the reconstruction nodes (empty: a bound "calibration" artifact).
  std::string calibration_path;
  // Further parameters of scan.marker_recon (e.g. the diagnostic test_noise_px).
  ParamSet marker_recon_config;
  // Parameters of scan.tracking.
  ParamSet tracking_config;
  // Parameters of scan.preview_fusion (voxel_mm: max(0.5, output point spacing)).
  ParamSet preview_config;
  // scan.fragment_fusion and scan.fragment_store after tracking (Block edges).
  bool fragments = false;
  // Parameters of scan.fragment_fusion (voxel_mm: the output point spacing) and of
  // scan.fragment_store ("path", used when the phase declares no fragment_store artifact).
  ParamSet fragment_config;
  ParamSet store_config;
  // The "posed_frame" and "preview" graph outputs.
  bool outputs = true;
  // Capacity of every edge and of the "posed_frame" output binding (packets, >= 1); the
  // "preview" output always holds one (merged) packet.
  std::size_t edge_capacity = 2;
};

// Builds the graph against `registry` (where register_all() registered the scanner nodes).
Result<GraphRevision> build_main_graph(const NodeRegistry& registry,
                                       const MainGraphOptions& options);

}  // namespace fe::scanner
