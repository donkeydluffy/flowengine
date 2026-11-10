// scan.laser_recon and scan.marker_recon (flowengine_scanner/nodes.h).
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/config.h"
#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "flowengine_scanner/camera.h"
#include "flowengine_scanner/nodes.h"
#include "flowengine_scanner/payloads.h"
#include "flowengine_scanner/random.h"
#include "flowengine_scanner/recon.h"
#include "node_support.h"

namespace fe::scanner::detail {
namespace {

// Port indices of scan.laser_recon.
constexpr std::size_t kStripesLeftPort = 0;
constexpr std::size_t kStripesRightPort = 1;
constexpr std::size_t kMarkersPort = 2;
constexpr std::int64_t kNsPerMs = 1'000'000;
// Wall-clock time an incomplete frame waits in the "frame" group before it is dropped.
constexpr std::int64_t kDefaultTimeoutMs = 500;

template <typename T>
using Decoder = Result<T> (*)(const std::uint8_t*, std::size_t);

// The single payload of an input packet, decoded.
template <typename T>
Result<T> decode_input(const Packet& packet, Decoder<T> decode, const char* what) {
  if (packet.payload_count() != 1) {
    return invalid_argument_error(std::string(what) + " packet must have one payload");
  }
  const BufferView& view = packet.payload(0);
  return decode(reinterpret_cast<const std::uint8_t*>(view.data()),  // NOLINT(*-reinterpret-cast)
                view.length());
}

class LaserRecon final : public Node {
 public:
  static NodeDescriptor descriptor() {
    NodeDescriptor d;
    d.type_id = std::string(kLaserReconType);
    d.display_name = "Laser stereo reconstruction";
    d.version = {1, 0, 0};
    d.implementation_version = "scanner-p2";
    d.concurrency = Concurrency::instance_serial();
    d.state = StateKind::Stateless;
    d.inputs.push_back(PortDescriptor::of("stripes_left", std::string(kStripes2DDataType)));
    d.inputs.push_back(PortDescriptor::of("stripes_right", std::string(kStripes2DDataType)));
    d.inputs.push_back(PortDescriptor::of("markers", std::string(kMarkers2DDataType)));
    d.outputs.push_back(PortDescriptor::of("points3d", std::string(kPoints3DDataType)));
    InputGroupDescriptor group;
    group.id = "frame";
    group.ports = {"stripes_left", "stripes_right", "markers"};
    group.matchers = {MatcherKind::ExactKey};
    group.defaults = InputGroupConfig::exact_key({PacketField::sequence()});
    group.defaults.timeout_ns = kDefaultTimeoutMs * kNsPerMs;
    group.defaults.missing = MissingPolicy::DropIncomplete;
    d.input_groups.push_back(std::move(group));
    d.params.push_back(calibration_path_param());
    return d;
  }

  Status configure(const NodeConfig& config) override {
    calibration_path_ = value_or<std::string>(config.values, "calibration_path", "");
    return validate_laser_recon_options(options_);
  }

  Status prepare(LifecycleContext& ctx) override {
    FE_ASSIGN_OR_RETURN(calibration_, load_calibration(ctx, calibration_path_, 1));
    FE_ASSIGN_OR_RETURN(payloads_, make_payload_pool(ctx, "points3d"));
    return {};
  }

  Status process(ProcessContext& ctx) override {
    const Packet* left = ctx.input(kStripesLeftPort);
    const Packet* right = ctx.input(kStripesRightPort);
    const Packet* markers = ctx.input(kMarkersPort);
    if (left == nullptr || right == nullptr || markers == nullptr) {
      return {};
    }
    FE_ASSIGN_OR_RETURN(const Stripes2D l, decode_input(*left, &decode_stripes2d, "stripes_left"));
    FE_ASSIGN_OR_RETURN(const Stripes2D r,
                        decode_input(*right, &decode_stripes2d, "stripes_right"));
    FE_ASSIGN_OR_RETURN(const Markers2D m, decode_input(*markers, &decode_markers2d, "markers"));
    FE_RETURN_IF_ERROR(reconstruct_laser(calibration_, l, r, m, options_, points_));
    return emit_payload(ctx, 0, *left, payloads_, encode_points3d(points_));
  }

 private:
  LaserReconOptions options_;
  std::string calibration_path_;
  StereoCalibration calibration_;
  BufferPool payloads_;
  Points3D points_;
};

class MarkerRecon final : public Node {
 public:
  static NodeDescriptor descriptor() {
    const MarkerReconOptions defaults;
    NodeDescriptor d;
    d.type_id = std::string(kMarkerReconType);
    d.display_name = "Marker stereo reconstruction";
    d.version = {1, 0, 0};
    d.implementation_version = "scanner-p2";
    d.concurrency = Concurrency::instance_serial();
    d.state = StateKind::Stateless;
    d.inputs.push_back(PortDescriptor::of("markers", std::string(kMarkers2DDataType)));
    d.outputs.push_back(PortDescriptor::of("markers3d", std::string(kMarkers3DDataType)));
    d.params.push_back(calibration_path_param());
    d.params.push_back(double_param("marker_diameter_mm", defaults.marker_diameter_mm, {0.1, 1000},
                                    ParamCategory::Initialization,
                                    "Diameter of the circular markers (mm)."));
    d.params.push_back(double_param("test_noise_px", 0, {0, 10}, ParamCategory::Run,
                                    "Diagnostic: Gaussian noise (sigma, px) added to every "
                                    "ellipse centre before triangulation, to make tracking "
                                    "drift in simulations (0: off)."));
    d.params.push_back(int_param("test_noise_seed", 1, {0, 1 << 30}, ParamCategory::Run,
                                 "Seed of test_noise_px (with the frame and the camera)."));
    return d;
  }

  Status configure(const NodeConfig& config) override {
    calibration_path_ = value_or<std::string>(config.values, "calibration_path", "");
    options_.marker_diameter_mm =
        value_or<double>(config.values, "marker_diameter_mm", options_.marker_diameter_mm);
    noise_px_ = value_or<double>(config.values, "test_noise_px", 0.0);
    noise_seed_ =
        static_cast<std::uint64_t>(value_or<std::int64_t>(config.values, "test_noise_seed", 1));
    return validate_marker_recon_options(options_);
  }

  Status prepare(LifecycleContext& ctx) override {
    FE_ASSIGN_OR_RETURN(calibration_, load_calibration(ctx, calibration_path_, 0));
    FE_ASSIGN_OR_RETURN(payloads_, make_payload_pool(ctx, "markers3d"));
    return {};
  }

  Status process(ProcessContext& ctx) override {
    const Packet* markers = ctx.input(0);
    if (markers == nullptr) {
      return {};
    }
    FE_ASSIGN_OR_RETURN(Markers2D m, decode_input(*markers, &decode_markers2d, "markers"));
    if (m.width != calibration_.left.width || m.height != calibration_.left.height) {
      return invalid_argument_error("markers image size differs from the calibration");
    }
    if (noise_px_ > 0) {
      // Deterministic per frame and camera, whatever the thread.
      for (std::uint64_t cam = 0; cam < 2; ++cam) {
        Rng rng(mix_seed(noise_seed_, m.frame, cam));
        for (Ellipse2D& e : cam == 0 ? m.left : m.right) {
          e.center.x += noise_px_ * rng.normal();
          e.center.y += noise_px_ * rng.normal();
        }
      }
    }
    FE_RETURN_IF_ERROR(reconstruct_markers(calibration_, m, options_, markers3d_));
    return emit_payload(ctx, 0, *markers, payloads_, encode_markers3d(markers3d_));
  }

 private:
  MarkerReconOptions options_;
  std::string calibration_path_;
  double noise_px_ = 0;
  std::uint64_t noise_seed_ = 1;
  StereoCalibration calibration_;
  BufferPool payloads_;
  Markers3D markers3d_;
};

}  // namespace

Status register_reconstruction_nodes(NodeRegistry& registry) {
  FE_RETURN_IF_ERROR(registry.register_node<LaserRecon>());
  return registry.register_node<MarkerRecon>();
}

}  // namespace fe::scanner::detail
