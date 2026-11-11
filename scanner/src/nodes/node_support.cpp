#include "node_support.h"

#include <cstring>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "flowengine/artifact.h"
#include "flowengine/buffer_view.h"
#include "flowengine/phase_context.h"

#include "flowengine_scanner/ground_truth.h"
#include "flowengine_scanner/nodes.h"

namespace fe::scanner::detail {

namespace {

// Payload size classes: 64 KiB, 1 MiB, 16 MiB, 256 MiB, with the blocks each may have alive
// at once (every packet of a run may be held downstream).
constexpr std::size_t kSmallestClass = std::size_t{64} << 10U;
constexpr std::size_t kClassCount = 4;
constexpr std::size_t kClassStepBits = 4;
constexpr std::uint32_t kSmallBlocks = 4096;
constexpr std::uint32_t kLargeBlocks = 64;

// The pool registered under `name` (see node_task_pool()); expired entries are dropped here.
std::shared_ptr<TaskPool> shared_task_pool(const std::string& name) {
  static std::mutex mutex;
  static std::map<std::string, std::weak_ptr<TaskPool>, std::less<>> pools;
  const std::scoped_lock lock(mutex);
  for (auto it = pools.begin(); it != pools.end();) {
    it = it->second.expired() ? pools.erase(it) : std::next(it);
  }
  std::weak_ptr<TaskPool>& entry = pools[name];
  std::shared_ptr<TaskPool> pool = entry.lock();
  if (pool == nullptr) {
    pool = std::make_shared<TaskPool>();
    entry = pool;
  }
  return pool;
}

}  // namespace

ParamSpec int_param(std::string id, std::int64_t default_value, ParamRange range,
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

ParamSpec double_param(std::string id, double default_value, ParamRange range,
                       ParamCategory category, std::string help) {
  ParamSpec spec = int_param(std::move(id), 0, range, category, std::move(help));
  spec.type = ParamType::Double;
  spec.default_value = default_value;
  return spec;
}

ParamSpec string_param(std::string id, std::string default_value, ParamCategory category,
                       std::string help) {
  ParamSpec spec;
  spec.id = std::move(id);
  spec.type = ParamType::String;
  spec.default_value = std::move(default_value);
  spec.update_mode = UpdateMode::Cold;
  spec.category = category;
  spec.help = std::move(help);
  return spec;
}

ParamSpec enum_param(std::string id, std::vector<std::string> values, std::string default_value,
                     ParamCategory category, std::string help) {
  ParamSpec spec = string_param(std::move(id), std::move(default_value), category, std::move(help));
  spec.type = ParamType::Enum;
  spec.enum_values = std::move(values);
  return spec;
}

ParamSpec workers_param(std::int64_t default_value) {
  return int_param("workers", default_value, {0, 64}, ParamCategory::NodeConstruction,
                   "Thread Service threads that share an image's bands with the activation's "
                   "thread (0 = the activation's thread only).");
}

Result<GrayImageView> frame_image(const Packet& frames, std::size_t payload) {
  const auto* width = frames.metadata().get<std::int64_t>(kWidthKey);
  const auto* height = frames.metadata().get<std::int64_t>(kHeightKey);
  const auto* stride = frames.metadata().get<std::int64_t>(kStrideKey);
  // The calibration's image size limit; the stride bound keeps stride x height far from
  // overflow.
  constexpr std::int64_t kMaxSide = 65536;
  if (width == nullptr || height == nullptr || stride == nullptr || *width <= 0 || *height <= 0 ||
      *width > kMaxSide || *height > kMaxSide || *stride < *width || *stride > kMaxSide * 4) {
    return invalid_argument_error("frames packet without a valid image size and stride");
  }
  if (payload >= frames.payload_count()) {
    return invalid_argument_error("frames packet without image payload " + std::to_string(payload));
  }
  const BufferView& view = frames.payload(payload);
  const auto rows = static_cast<std::size_t>(*height);
  const auto row_bytes = static_cast<std::size_t>(*stride);
  // (length - width) / stride >= rows - 1, without a product that could wrap.
  const auto width_bytes = static_cast<std::size_t>(*width);
  if (view.length() < width_bytes || (view.length() - width_bytes) / row_bytes < rows - 1) {
    return invalid_argument_error("frames image payload " + std::to_string(payload) +
                                  " is shorter than its size");
  }
  GrayImageView image;
  image.data = reinterpret_cast<const std::uint8_t*>(view.data());  // NOLINT(*-reinterpret-cast)
  image.width = static_cast<int>(*width);
  image.height = static_cast<int>(*height);
  image.stride = row_bytes;
  return image;
}

Result<BufferPool> make_payload_pool(const LifecycleContext& ctx, std::string_view name) {
  BufferPoolOptions options;
  options.name = std::string(ctx.instance_id()) + "." + std::string(name);
  options.hooks = ctx.hooks();
  std::size_t size = kSmallestClass;
  for (std::size_t i = 0; i < kClassCount; ++i) {
    options.size_classes.push_back(SizeClassOptions{size, i < 2 ? kSmallBlocks : kLargeBlocks, 0});
    size <<= kClassStepBits;
  }
  return BufferPool::create(std::move(options));
}

Status emit_payload(ProcessContext& ctx, std::size_t port, const Packet& source, BufferPool& pool,
                    const std::vector<std::uint8_t>& bytes) {
  FE_ASSIGN_OR_RETURN(WritableLease lease, pool.acquire(bytes.size()));
  std::memcpy(lease.data(), bytes.data(), bytes.size());
  Packet packet;
  packet.header().sequence = source.header().sequence;
  packet.header().event_time_ns = source.header().event_time_ns;
  packet.header().stream_key = source.header().stream_key;
  FE_RETURN_IF_ERROR(packet.add_payload(BufferView(std::move(lease).publish())));
  return ctx.emit(port, std::move(packet));
}

ParamSpec pool_param() {
  return string_param("pool", "", ParamCategory::NodeConstruction,
                      "Nodes of this process with the same non-empty name share one task pool: "
                      "each adds its \"workers\" threads, and every thread helps whichever of "
                      "them has work. Empty: a pool of the node's own.");
}

std::shared_ptr<TaskPool> node_task_pool(const std::string& name) {
  return name.empty() ? std::make_shared<TaskPool>() : shared_task_pool(name);
}

Status start_workers(const LifecycleContext& ctx, const std::shared_ptr<TaskPool>& pool,
                     std::size_t count) {
  for (std::size_t i = 0; i < count; ++i) {
    NodeThreadOptions options;
    options.name = "worker-" + std::to_string(i);
    options.on_stop = [pool] { pool->wake(); };
    FE_RETURN_IF_ERROR(ctx.start_thread(std::move(options), [pool](ThreadContext& thread) {
      pool->worker_loop([&thread] { return thread.stop_requested(); });
    }));
  }
  return {};
}

ParamSpec calibration_path_param() {
  return string_param("calibration_path", "", ParamCategory::Initialization,
                      "calibration.bin used when no \"calibration\" artifact is bound to the "
                      "Run Plan phase.");
}

Result<StereoCalibration> load_calibration(const LifecycleContext& ctx, const std::string& path,
                                           std::size_t min_planes) {
  std::vector<std::uint8_t> file;
  const std::uint8_t* data = nullptr;
  std::size_t size = 0;
  std::string source;
  const PhaseContext phase = ctx.phase();
  const Artifact artifact = phase.valid() ? phase.input_artifact("calibration") : Artifact();
  if (artifact.valid() && artifact.data().length() > 0) {
    source = "artifact \"calibration\"";
    data = reinterpret_cast<const std::uint8_t*>(  // NOLINT(*-reinterpret-cast)
        artifact.data().data());
    size = artifact.data().length();
  } else {
    if (artifact.valid()) {
      source = "artifact \"calibration\" (" + artifact.info().uri + ")";
      FE_ASSIGN_OR_RETURN(file, read_file(artifact.info().uri));
    } else if (!path.empty()) {
      source = "calibration_path " + path;
      FE_ASSIGN_OR_RETURN(file, read_file(path));
    } else {
      return failed_precondition_error(
          "no calibration: bind a \"calibration\" artifact to the phase or set "
          "calibration_path");
    }
    data = file.data();
    size = file.size();
  }
  Result<StereoCalibration> calibration = decode_calibration(data, size);
  if (!calibration.ok()) {
    return Status(calibration.status().code(),
                  source + ": " + std::string(calibration.status().message()));
  }
  const Status valid = validate_calibration(*calibration, min_planes);
  if (!valid.ok()) {
    return Status(valid.code(), source + ": " + std::string(valid.message()));
  }
  return calibration;
}

}  // namespace fe::scanner::detail
