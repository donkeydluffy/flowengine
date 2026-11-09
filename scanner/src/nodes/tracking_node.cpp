// scan.tracking (flowengine_scanner/nodes.h): MarkerTracker as a node.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/config.h"
#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "flowengine_scanner/nodes.h"
#include "flowengine_scanner/payloads.h"
#include "flowengine_scanner/tracking.h"
#include "node_support.h"

namespace fe::scanner::detail {
namespace {

constexpr std::size_t kPointsPort = 0;
constexpr std::size_t kMarkersPort = 1;
constexpr std::int64_t kNsPerMs = 1'000'000;
// Wall-clock time an incomplete frame waits in the "frame" group before it is dropped.
constexpr std::int64_t kDefaultTimeoutMs = 500;

// The single payload of an input packet.
Result<const BufferView*> single_payload(const Packet& packet, const char* what) {
  if (packet.payload_count() != 1) {
    return invalid_argument_error(std::string(what) + " packet must have one payload");
  }
  return &packet.payload(0);
}

const std::uint8_t* bytes_of(const BufferView& view) {
  return reinterpret_cast<const std::uint8_t*>(view.data());  // NOLINT(*-reinterpret-cast)
}

class Tracking final : public Node {
 public:
  static NodeDescriptor descriptor() {
    const TrackingOptions defaults;
    NodeDescriptor d;
    d.type_id = std::string(kTrackingType);
    d.display_name = "Marker tracking";
    d.version = {1, 0, 0};
    d.implementation_version = "scanner-p3";
    d.concurrency = Concurrency::instance_serial();
    d.state = StateKind::RunScoped;
    d.inputs.push_back(PortDescriptor::of("points3d", std::string(kPoints3DDataType)));
    d.inputs.push_back(PortDescriptor::of("markers3d", std::string(kMarkers3DDataType)));
    d.outputs.push_back(PortDescriptor::of("posed_frame", std::string(kPosedFrameDataType)));
    InputGroupDescriptor group;
    group.id = "frame";
    group.ports = {"points3d", "markers3d"};
    group.matchers = {MatcherKind::ExactKey};
    group.defaults = InputGroupConfig::exact_key({PacketField::sequence()});
    group.defaults.timeout_ns = kDefaultTimeoutMs * kNsPerMs;
    group.defaults.missing = MissingPolicy::DropIncomplete;
    d.input_groups.push_back(std::move(group));
    d.params.push_back(int_param("min_markers", static_cast<std::int64_t>(defaults.min_markers),
                                 {3, 1000}, ParamCategory::Run, "Common markers a pose needs."));
    d.params.push_back(double_param("max_residual_mm", defaults.max_residual_mm, {1e-6, 100},
                                    ParamCategory::Run,
                                    "RMS marker residual above which a frame is lost (mm)."));
    OperationDescriptor reset;
    reset.id = std::string(kResetMapOperation);
    reset.display_name = "Reset marker map";
    reset.help =
        "Empties the marker map and starts a new world epoch; the next frame with "
        "enough markers defines the new world frame.";
    reset.mode = OperationMode::Sync;
    reset.result_type = "markers";
    d.operations.push_back(std::move(reset));
    return d;
  }

  Status configure(const NodeConfig& config) override {
    options_.min_markers = static_cast<std::size_t>(value_or<std::int64_t>(
        config.values, "min_markers", static_cast<std::int64_t>(options_.min_markers)));
    options_.min_bootstrap_markers = std::max(options_.min_bootstrap_markers, options_.min_markers);
    options_.max_residual_mm =
        value_or<double>(config.values, "max_residual_mm", options_.max_residual_mm);
    return validate_tracking_options(options_);
  }

  Status prepare(LifecycleContext& ctx) override {
    FE_ASSIGN_OR_RETURN(payloads_, make_payload_pool(ctx, "posed_frame"));
    return {};
  }

  // RunScoped: every run starts with an empty map (world epoch 0).
  Status start(LifecycleContext& /*ctx*/) override {
    const std::scoped_lock lock(mutex_);
    tracker_ = MarkerTracker(options_);
    return {};
  }

  Status process(ProcessContext& ctx) override {
    const Packet* points = ctx.input(kPointsPort);
    const Packet* markers = ctx.input(kMarkersPort);
    if (points == nullptr || markers == nullptr) {
      return {};
    }
    FE_ASSIGN_OR_RETURN(const BufferView* p, single_payload(*points, "points3d"));
    FE_ASSIGN_OR_RETURN(const BufferView* m, single_payload(*markers, "markers3d"));
    FE_RETURN_IF_ERROR(check_points3d(bytes_of(*p), p->length()));
    FE_ASSIGN_OR_RETURN(Markers3D decoded, decode_markers3d(bytes_of(*m), m->length()));
    // The packet's sequence identifies the frame (the matching key; gaps are dropped frames).
    decoded.frame = markers->header().sequence;
    {
      const std::scoped_lock lock(mutex_);
      tracker_.track(decoded, pose_);
    }
    return emit_payload(
        ctx, 0, *markers, payloads_,
        encode_posed_frame(pose_, bytes_of(*p), p->length(), bytes_of(*m), m->length()));
  }

  Status invoke(OperationContext& ctx) override {
    if (ctx.operation() != kResetMapOperation) {
      return Node::invoke(ctx);
    }
    const std::scoped_lock lock(mutex_);
    const auto cleared = static_cast<std::int64_t>(tracker_.markers().size());
    tracker_.reset();
    ctx.set_result("markers", cleared);
    ctx.set_result("world_epoch", static_cast<std::int64_t>(tracker_.world_epoch()));
    return {};
  }

 private:
  TrackingOptions options_;
  BufferPool payloads_;
  // Guards tracker_: invoke() runs concurrently with process() and between runs.
  std::mutex mutex_;
  MarkerTracker tracker_;
  FramePose pose_;
};

}  // namespace

Status register_tracking_node(NodeRegistry& registry) {
  return registry.register_node<Tracking>();
}

}  // namespace fe::scanner::detail
