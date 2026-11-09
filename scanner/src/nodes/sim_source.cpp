// scan.sim_source: the simulator as a source node (flowengine_scanner/nodes.h).
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/config.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/source.h"
#include "flowengine/status.h"

#include "flowengine_scanner/ground_truth.h"
#include "flowengine_scanner/image.h"
#include "flowengine_scanner/nodes.h"
#include "flowengine_scanner/scene.h"
#include "flowengine_scanner/simulator.h"

namespace fe::scanner {
namespace {

constexpr double kNsPerSecond = 1e9;
// Event times saturate here (about 285 years) instead of overflowing int64.
constexpr double kMaxEventTimeNs = 9e18;
// Payload buffers alive at once, per size class (see fe.ref.counter_source: every packet of
// a run may be held downstream).
constexpr std::uint64_t kMaxPayloadBlocks = 4096;

struct IntRange {
  double min = 0;
  double max = 0;
};

ParamSpec int_param(std::string id, std::int64_t default_value, IntRange range,
                    ParamCategory category, std::string help) {
  ParamSpec spec;
  spec.id = std::move(id);
  spec.type = ParamType::Int;
  spec.default_value = default_value;
  spec.min = range.min;
  spec.max = range.max;
  spec.update_mode = UpdateMode::Cold;
  spec.category = category;
  spec.help = std::move(help);
  return spec;
}

ParamSpec double_param(std::string id, double default_value, IntRange range, ParamCategory category,
                       std::string help) {
  ParamSpec spec = int_param(std::move(id), 0, range, category, std::move(help));
  spec.type = ParamType::Double;
  spec.default_value = default_value;
  return spec;
}

template <typename T>
T value_or(const ParamSet& values, std::string_view id, const T& fallback) {
  const T* value = values.get<T>(id);
  return value != nullptr ? *value : fallback;
}

class SimSource final : public Node {
 public:
  static NodeDescriptor descriptor() {
    const SimulatorConfig defaults;
    NodeDescriptor d;
    d.type_id = std::string(kSimSourceType);
    d.display_name = "Simulated stereo laser scanner";
    d.version = {1, 0, 0};
    d.implementation_version = "scanner-p1";
    d.concurrency = Concurrency::dedicated_thread();
    d.state = StateKind::Stateless;
    d.source_recovery = SourceRecovery::Offset;
    d.outputs.push_back(PortDescriptor::of("frames", std::string(kFramesDataType)));
    ParamSpec scene;
    scene.id = "scene";
    scene.type = ParamType::Enum;
    scene.enum_values = {"plane", "sphere", "box", "test_part"};
    scene.default_value = std::string("test_part");
    scene.update_mode = UpdateMode::Cold;
    scene.category = ParamCategory::Initialization;
    scene.help = "Procedural scene (ignored when ply_path is set).";
    d.params.push_back(std::move(scene));
    ParamSpec ply;
    ply.id = "ply_path";
    ply.type = ParamType::String;
    ply.default_value = std::string();
    ply.update_mode = UpdateMode::Cold;
    ply.category = ParamCategory::Initialization;
    ply.help = "PLY mesh (mm) used instead of the preset scene; empty = preset.";
    d.params.push_back(std::move(ply));
    d.params.push_back(int_param("width", defaults.width, {16, 16384},
                                 ParamCategory::Initialization, "Image width (px)."));
    d.params.push_back(int_param("height", defaults.height, {16, 16384},
                                 ParamCategory::Initialization, "Image height (px)."));
    d.params.push_back(int_param("laser_planes", defaults.laser_planes, {1, 64},
                                 ParamCategory::Initialization, "Number of laser planes."));
    d.params.push_back(int_param("frames", static_cast<std::int64_t>(defaults.frames), {0, 1e12},
                                 ParamCategory::Run, "Frames to emit."));
    d.params.push_back(double_param("fps", defaults.fps, {1e-3, 1e6}, ParamCategory::Run,
                                    "Frame rate (event time = index / fps)."));
    d.params.push_back(int_param("seed", static_cast<std::int64_t>(defaults.seed),
                                 {0, 9007199254740992.0}, ParamCategory::Run,
                                 "Seed of marker placement and sensor noise."));
    d.params.push_back(double_param("noise", defaults.noise_sigma, {0, 64}, ParamCategory::Run,
                                    "Sensor noise sigma (DN)."));
    return d;
  }

  Status configure(const NodeConfig& config) override {
    FE_ASSIGN_OR_RETURN(config_, sim_source_config(config.values));
    return {};
  }

  Status prepare(LifecycleContext& ctx) override {
    FE_ASSIGN_OR_RETURN(Simulator sim, Simulator::create(config_));
    const std::size_t truth_bytes = sim.max_ground_truth_bytes();
    simulator_ = std::move(sim);
    image_bytes_ =
        static_cast<std::size_t>(config_.width) * static_cast<std::size_t>(config_.height);
    const auto frames = std::clamp<std::uint64_t>(config_.frames, 1, kMaxPayloadBlocks);
    BufferPoolOptions options;
    options.name = std::string(ctx.instance_id()) + ".frames";
    options.hooks = ctx.hooks();
    // A payload takes the smallest class it fits. The ground truth's size varies per frame:
    // below truth_bytes it may land in the image class, so that class must hold it too.
    options.size_classes.push_back(
        SizeClassOptions{image_bytes_, static_cast<std::uint32_t>(3 * frames), 0});
    if (truth_bytes > image_bytes_) {
      options.size_classes.push_back(
          SizeClassOptions{truth_bytes, static_cast<std::uint32_t>(frames), 0});
    }
    FE_ASSIGN_OR_RETURN(pool_, BufferPool::create(std::move(options)));
    return {};
  }

  Status initialize_state(InitializeStateContext& ctx) override {
    const SourceCheckpoint* position = ctx.source_position();
    resume_ = position != nullptr && position->has_position ? position->position.offset : 0;
    return {};
  }

  Status start(LifecycleContext& /*ctx*/) override {
    next_ = resume_;
    resume_ = 0;
    return {};
  }

  Status process(ProcessContext& ctx) override {
    if (!simulator_ || next_ >= config_.frames || ctx.cancelled()) {
      ctx.source_done();
      return {};
    }
    FE_ASSIGN_OR_RETURN(Packet packet, render_packet(*simulator_, next_));
    FE_RETURN_IF_ERROR(ctx.emit(0, std::move(packet)));
    ++next_;
    SourcePosition position;
    position.offset = next_;
    position.total = config_.frames;
    FE_RETURN_IF_ERROR(ctx.report_position(position));
    if (next_ >= config_.frames) {
      ctx.source_done();
    }
    return {};
  }

 private:
  Result<Packet> render_packet(const Simulator& simulator, std::uint64_t index) {
    FE_RETURN_IF_ERROR(simulator.render(index, frame_));
    Packet packet;
    packet.header().sequence = index;
    packet.header().event_time_ns = std::llround(
        std::min(static_cast<double>(index) * kNsPerSecond / config_.fps, kMaxEventTimeNs));
    Metadata& metadata = packet.metadata();
    FE_RETURN_IF_ERROR(metadata.set_int(kWidthKey, config_.width));
    FE_RETURN_IF_ERROR(metadata.set_int(kHeightKey, config_.height));
    FE_RETURN_IF_ERROR(
        metadata.set_int(kStrideKey, static_cast<std::int64_t>(frame_.left.stride())));
    FE_RETURN_IF_ERROR(add_payload(packet, frame_.left.data(), frame_.left.size_bytes()));
    FE_RETURN_IF_ERROR(add_payload(packet, frame_.right.data(), frame_.right.size_bytes()));
    const std::vector<std::uint8_t> truth = encode_ground_truth(frame_.truth);
    FE_RETURN_IF_ERROR(add_payload(packet, truth.data(), truth.size()));
    return packet;
  }

  Status add_payload(Packet& packet, const std::uint8_t* data, std::size_t size) {
    FE_ASSIGN_OR_RETURN(WritableLease lease, pool_.acquire(size));
    std::memcpy(lease.data(), data, size);
    return packet.add_payload(BufferView(std::move(lease).publish()));
  }

  SimulatorConfig config_;
  std::optional<Simulator> simulator_;
  BufferPool pool_;
  std::size_t image_bytes_ = 0;
  StereoFrame frame_;
  std::uint64_t resume_ = 0;
  std::uint64_t next_ = 0;
};

}  // namespace

Result<SimulatorConfig> sim_source_config(const ParamSet& values) {
  SimulatorConfig config;
  FE_ASSIGN_OR_RETURN(config.scene,
                      parse_scene_preset(value_or<std::string>(values, "scene", "test_part")));
  config.ply_path = value_or<std::string>(values, "ply_path", "");
  config.width = static_cast<int>(value_or<std::int64_t>(values, "width", config.width));
  config.height = static_cast<int>(value_or<std::int64_t>(values, "height", config.height));
  config.laser_planes =
      static_cast<int>(value_or<std::int64_t>(values, "laser_planes", config.laser_planes));
  config.frames = static_cast<std::uint64_t>(std::max<std::int64_t>(
      0, value_or<std::int64_t>(values, "frames", static_cast<std::int64_t>(config.frames))));
  config.fps = value_or<double>(values, "fps", config.fps);
  config.seed = static_cast<std::uint64_t>(
      value_or<std::int64_t>(values, "seed", static_cast<std::int64_t>(config.seed)));
  config.noise_sigma = value_or<double>(values, "noise", config.noise_sigma);
  return config;
}

Status register_all(NodeRegistry& registry) {
  return registry.register_node<SimSource>();
}

}  // namespace fe::scanner
