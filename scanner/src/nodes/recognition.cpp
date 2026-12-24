// scan.laser_extract and scan.marker_detect (flowengine_scanner/nodes.h).
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/config.h"
#include "flowengine/node.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "flowengine_scanner/markers.h"
#include "flowengine_scanner/nodes.h"
#include "flowengine_scanner/parallel.h"
#include "flowengine_scanner/payloads.h"
#include "flowengine_scanner/stripes.h"
#include "node_support.h"

namespace fe::scanner::detail {
namespace {

constexpr std::int64_t kDefaultWorkers = 3;

class LaserExtract final : public Node {
 public:
  static NodeDescriptor descriptor() {
    NodeDescriptor d;
    d.type_id = std::string(kLaserExtractType);
    d.display_name = "Laser stripe extraction";
    d.version = {1, 0, 0};
    d.implementation_version = "scanner-p2";
    d.concurrency = Concurrency::instance_serial();
    d.state = StateKind::Stateless;
    d.inputs.push_back(PortDescriptor::of("frames", std::string(kFramesDataType)));
    d.outputs.push_back(PortDescriptor::of("stripes2d", std::string(kStripes2DDataType)));
    d.params.push_back(enum_param("camera", {"left", "right"}, "left",
                                  ParamCategory::NodeConstruction,
                                  "Image of the frames packet to extract: left (payload 0) or "
                                  "right (payload 1)."));
    d.params.push_back(workers_param(kDefaultWorkers));
    d.params.push_back(pool_param());
    return d;
  }

  Status configure(const NodeConfig& config) override {
    camera_ = value_or<std::string>(config.values, "camera", "left") == "right" ? kRightCamera
                                                                                : kLeftCamera;
    workers_ =
        static_cast<std::size_t>(value_or<std::int64_t>(config.values, "workers", kDefaultWorkers));
    pool_ = value_or<std::string>(config.values, "pool", "");
    return validate_stripe_options(options_);
  }

  Status prepare(LifecycleContext& ctx) override {
    FE_ASSIGN_OR_RETURN(payloads_, make_payload_pool(ctx, "stripes2d"));
    tasks_ = node_task_pool(pool_);
    return start_workers(ctx, tasks_, workers_);
  }

  Status process(ProcessContext& ctx) override {
    const Packet* frames = ctx.input(0);
    if (frames == nullptr) {
      return {};
    }
    FE_ASSIGN_OR_RETURN(
        const GrayImageView image,
        frame_image(*frames, camera_ == kLeftCamera ? kLeftImagePayload : kRightImagePayload));
    stripes_.frame = frames->header().sequence;
    stripes_.camera = camera_;
    FE_RETURN_IF_ERROR(extract_stripes(image, options_, stripes_, tasks_.get()));
    return emit_payload(ctx, 0, *frames, payloads_, encode_stripes2d(stripes_));
  }

 private:
  StripeExtractorOptions options_;
  std::uint32_t camera_ = kLeftCamera;
  std::size_t workers_ = 0;
  std::string pool_;
  std::shared_ptr<TaskPool> tasks_;
  BufferPool payloads_;
  Stripes2D stripes_;
};

class MarkerDetect final : public Node {
 public:
  static NodeDescriptor descriptor() {
    NodeDescriptor d;
    d.type_id = std::string(kMarkerDetectType);
    d.display_name = "Marker detection";
    d.version = {1, 0, 0};
    d.implementation_version = "scanner-p2";
    d.concurrency = Concurrency::instance_serial();
    d.state = StateKind::Stateless;
    d.inputs.push_back(PortDescriptor::of("frames", std::string(kFramesDataType)));
    d.outputs.push_back(PortDescriptor::of("markers2d", std::string(kMarkers2DDataType)));
    d.params.push_back(workers_param(kDefaultWorkers));
    d.params.push_back(pool_param());
    return d;
  }

  Status configure(const NodeConfig& config) override {
    workers_ =
        static_cast<std::size_t>(value_or<std::int64_t>(config.values, "workers", kDefaultWorkers));
    pool_ = value_or<std::string>(config.values, "pool", "");
    return validate_marker_options(options_);
  }

  Status prepare(LifecycleContext& ctx) override {
    FE_ASSIGN_OR_RETURN(payloads_, make_payload_pool(ctx, "markers2d"));
    tasks_ = node_task_pool(pool_);
    return start_workers(ctx, tasks_, workers_);
  }

  Status process(ProcessContext& ctx) override {
    const Packet* frames = ctx.input(0);
    if (frames == nullptr) {
      return {};
    }
    FE_ASSIGN_OR_RETURN(const GrayImageView left, frame_image(*frames, kLeftImagePayload));
    FE_ASSIGN_OR_RETURN(const GrayImageView right, frame_image(*frames, kRightImagePayload));
    markers_.frame = frames->header().sequence;
    markers_.width = left.width;
    markers_.height = left.height;
    FE_RETURN_IF_ERROR(detect_markers(left, options_, markers_.left, tasks_.get()));
    FE_RETURN_IF_ERROR(detect_markers(right, options_, markers_.right, tasks_.get()));
    return emit_payload(ctx, 0, *frames, payloads_, encode_markers2d(markers_));
  }

 private:
  MarkerDetectorOptions options_;
  std::size_t workers_ = 0;
  std::string pool_;
  std::shared_ptr<TaskPool> tasks_;
  BufferPool payloads_;
  Markers2D markers_;
};

}  // namespace

Status register_recognition_nodes(NodeRegistry& registry) {
  FE_RETURN_IF_ERROR(registry.register_node<LaserExtract>());
  return registry.register_node<MarkerDetect>();
}

}  // namespace fe::scanner::detail
