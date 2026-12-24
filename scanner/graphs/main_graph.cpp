#include "flowengine_scanner/main_graph.h"

#include <atomic>
#include <cstdint>
#include <string>

#include "flowengine/config.h"
#include "flowengine/graph.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"

#include "flowengine_scanner/nodes.h"

namespace fe::scanner {

Result<GraphRevision> build_main_graph(const NodeRegistry& registry,
                                       const MainGraphOptions& options) {
  if (options.edge_capacity < 1) {
    return invalid_argument_error("main graph: edge_capacity must be at least 1");
  }
  const auto id = [](std::string_view s) { return std::string(s); };
  // One task pool for the three recognition nodes, named per call so that graphs built
  // separately never share it.
  static std::atomic<std::uint64_t> graphs{0};
  const std::string pool = "scan_main." + std::to_string(graphs.fetch_add(1) + 1);
  NodeOptions source;
  source.config = options.source_config;
  NodeOptions left;
  left.config.set("camera", std::string("left"));
  left.config.set("workers", options.workers);
  left.config.set("pool", pool);
  NodeOptions right;
  right.config.set("camera", std::string("right"));
  right.config.set("workers", options.workers);
  right.config.set("pool", pool);
  NodeOptions detect;
  detect.config.set("workers", options.workers);
  detect.config.set("pool", pool);
  NodeOptions recon;
  recon.config.set("calibration_path", options.calibration_path);
  NodeOptions marker_recon;
  marker_recon.config = options.marker_recon_config;
  marker_recon.config.set("calibration_path", options.calibration_path);
  NodeOptions tracking;
  tracking.config = options.tracking_config;
  NodeOptions preview;
  preview.config = options.preview_config;
  const EdgeOptions block = EdgeOptions::with_policy(QueueFullPolicy::Block, options.edge_capacity);
  const EdgeOptions drop_oldest =
      EdgeOptions::with_policy(QueueFullPolicy::DropOldest, options.edge_capacity);
  EdgeOptions coalesce = EdgeOptions::with_policy(QueueFullPolicy::Coalesce, 1);
  FE_ASSIGN_OR_RETURN(coalesce.coalesce, preview_delta_coalesce());

  GraphBuilder builder(options.name, registry);
  builder.add_node(id(kMainSourceNode), options.source_type, source)
      .add_node(id(kMainExtractLeftNode), id(kLaserExtractType), left)
      .add_node(id(kMainExtractRightNode), id(kLaserExtractType), right)
      .add_node(id(kMainDetectNode), id(kMarkerDetectType), detect)
      .add_node(id(kMainLaserReconNode), id(kLaserReconType), recon)
      .add_node(id(kMainMarkerReconNode), id(kMarkerReconType), marker_recon)
      .add_node(id(kMainTrackingNode), id(kTrackingType), tracking)
      .add_node(id(kMainPreviewFusionNode), id(kPreviewFusionType), preview)
      .connect({id(kMainSourceNode), "frames"}, {id(kMainExtractLeftNode), "frames"}, block)
      .connect({id(kMainSourceNode), "frames"}, {id(kMainExtractRightNode), "frames"}, block)
      .connect({id(kMainSourceNode), "frames"}, {id(kMainDetectNode), "frames"}, block)
      .connect({id(kMainExtractLeftNode), "stripes2d"}, {id(kMainLaserReconNode), "stripes_left"},
               block)
      .connect({id(kMainExtractRightNode), "stripes2d"}, {id(kMainLaserReconNode), "stripes_right"},
               block)
      .connect({id(kMainDetectNode), "markers2d"}, {id(kMainLaserReconNode), "markers"}, block)
      .connect({id(kMainDetectNode), "markers2d"}, {id(kMainMarkerReconNode), "markers"}, block)
      .connect({id(kMainLaserReconNode), "points3d"}, {id(kMainTrackingNode), "points3d"}, block)
      .connect({id(kMainMarkerReconNode), "markers3d"}, {id(kMainTrackingNode), "markers3d"}, block)
      .connect({id(kMainTrackingNode), "posed_frame"}, {id(kMainPreviewFusionNode), "posed_frame"},
               drop_oldest);
  if (options.fragments) {
    NodeOptions fusion;
    fusion.config = options.fragment_config;
    NodeOptions store;
    store.config = options.store_config;
    builder.add_node(id(kMainFragmentFusionNode), id(kFragmentFusionType), fusion)
        .add_node(id(kMainFragmentStoreNode), id(kFragmentStoreType), store)
        .connect({id(kMainTrackingNode), "posed_frame"},
                 {id(kMainFragmentFusionNode), "posed_frame"}, block)
        .connect({id(kMainFragmentFusionNode), "fragment"},
                 {id(kMainFragmentStoreNode), "fragment"}, block);
  }
  if (options.outputs) {
    builder.add_output(id(kPosedFrameOutput), {id(kMainTrackingNode), "posed_frame"}, block)
        .add_output(id(kPreviewOutput), {id(kMainPreviewFusionNode), "preview_delta"}, coalesce);
  }
  return builder.build();
}

}  // namespace fe::scanner
