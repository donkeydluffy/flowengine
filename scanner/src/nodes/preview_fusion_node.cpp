// scan.preview_fusion (flowengine_scanner/nodes.h): PreviewFusion as a node, and the Coalesce
// function of its graph output.
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/config.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "flowengine_scanner/nodes.h"
#include "flowengine_scanner/payloads.h"
#include "flowengine_scanner/preview.h"
#include "node_support.h"

namespace fe::scanner {
namespace detail {
namespace {

const std::uint8_t* bytes_of(const BufferView& view) {
  return reinterpret_cast<const std::uint8_t*>(view.data());  // NOLINT(*-reinterpret-cast)
}

class PreviewFusionNode final : public Node {
 public:
  static NodeDescriptor descriptor() {
    const PreviewFusionOptions defaults;
    NodeDescriptor d;
    d.type_id = std::string(kPreviewFusionType);
    d.display_name = "Preview fusion";
    d.version = {1, 0, 0};
    d.implementation_version = "scanner-p4";
    d.concurrency = Concurrency::instance_serial();
    d.state = StateKind::RunScoped;
    d.inputs.push_back(PortDescriptor::of("posed_frame", std::string(kPosedFrameDataType)));
    d.outputs.push_back(PortDescriptor::of("preview_delta", std::string(kPreviewDeltaDataType)));
    d.params.push_back(double_param("voxel_mm", defaults.voxel_mm, {kMinPreviewVoxelMm, 100},
                                    ParamCategory::Run,
                                    "Preview voxel size (mm): max(0.5, output point spacing)."));
    d.params.push_back(int_param("normal_radius", defaults.normal_radius, {1, 3},
                                 ParamCategory::Run,
                                 "Normal fit neighbourhood, voxels on each side (1: 3x3x3)."));
    OperationDescriptor snapshot;
    snapshot.id = std::string(kExportSnapshotOperation);
    snapshot.display_name = "Export preview snapshot";
    snapshot.help =
        "Writes the current preview point cloud (one point per voxel, with normal and weight) "
        "as binary PLY to `path` (nothing is written when it is empty) and returns its counts "
        "and digest.";
    snapshot.params.push_back(string_param("path", "", ParamCategory::Run,
                                           "PLY file to write; empty: counts and digest only."));
    snapshot.mode = OperationMode::Sync;
    snapshot.result_type = "snapshot";
    d.operations.push_back(std::move(snapshot));
    return d;
  }

  Status configure(const NodeConfig& config) override {
    options_.voxel_mm = value_or<double>(config.values, "voxel_mm", options_.voxel_mm);
    options_.normal_radius = static_cast<int>(value_or<std::int64_t>(
        config.values, "normal_radius", static_cast<std::int64_t>(options_.normal_radius)));
    return validate_preview_fusion_options(options_);
  }

  Status prepare(LifecycleContext& ctx) override {
    FE_ASSIGN_OR_RETURN(payloads_, make_payload_pool(ctx, "preview_delta"));
    return {};
  }

  // RunScoped: every run starts with an empty grid; its first delta resets the consumer.
  Status start(LifecycleContext& /*ctx*/) override {
    const std::scoped_lock lock(mutex_);
    fusion_ = PreviewFusion(options_);
    has_sequence_ = false;
    sequence_gaps_ = 0;
    return {};
  }

  Status process(ProcessContext& ctx) override {
    const Packet* packet = ctx.input(0);
    if (packet == nullptr) {
      return {};
    }
    if (packet->payload_count() != 1) {
      return invalid_argument_error("posed_frame packet must have one payload");
    }
    const BufferView& view = packet->payload(0);
    FE_ASSIGN_OR_RETURN(const PosedFrame frame, decode_posed_frame(bytes_of(view), view.length()));
    std::vector<std::uint8_t> bytes;
    {
      const std::scoped_lock lock(mutex_);
      const std::uint64_t sequence = packet->header().sequence;
      if (has_sequence_ && sequence > last_sequence_ + 1) {
        sequence_gaps_ += sequence - last_sequence_ - 1;
      }
      has_sequence_ = true;
      last_sequence_ = sequence;
      fusion_.integrate(frame.pose, frame.points);
      if (!fusion_.take_delta(delta_)) {
        return {};
      }
      bytes = encode_preview_delta(delta_);
    }
    return emit_payload(ctx, 0, *packet, payloads_, bytes);
  }

  Status invoke(OperationContext& ctx) override {
    if (ctx.operation() != kExportSnapshotOperation) {
      return Node::invoke(ctx);
    }
    const auto* path = ctx.args().get<std::string>("path");
    std::vector<PreviewBlock> blocks;
    PreviewFusionStats stats;
    std::uint64_t gaps = 0;
    std::uint32_t epoch = 0;
    {
      const std::scoped_lock lock(mutex_);
      fusion_.snapshot(blocks);
      stats = fusion_.stats();
      gaps = sequence_gaps_;
      epoch = fusion_.world_epoch();
    }
    std::size_t voxels = 0;
    for (const PreviewBlock& b : blocks) {
      voxels += b.voxels.size();
    }
    if (path != nullptr && !path->empty()) {
      FE_RETURN_IF_ERROR(write_preview_ply(*path, blocks));
    }
    const auto i64 = [](std::uint64_t v) { return static_cast<std::int64_t>(v); };
    ctx.set_result("blocks", i64(blocks.size()));
    ctx.set_result("voxels", i64(voxels));
    // The bits of the unsigned digest (PreviewMirror::digest()).
    ctx.set_result("digest", i64(preview_digest(blocks)));
    ctx.set_result("world_epoch", i64(epoch));
    ctx.set_result("frames_fused", i64(stats.frames_fused));
    ctx.set_result("frames_lost", i64(stats.frames_lost));
    ctx.set_result("deltas", i64(stats.deltas));
    ctx.set_result("resets", i64(stats.resets));
    ctx.set_result("sequence_gaps", i64(gaps));
    return {};
  }

 private:
  PreviewFusionOptions options_;
  BufferPool payloads_;
  // Guards the state below: invoke() runs concurrently with process() and between runs.
  std::mutex mutex_;
  PreviewFusion fusion_;
  PreviewDelta delta_;
  bool has_sequence_ = false;
  std::uint64_t last_sequence_ = 0;
  std::uint64_t sequence_gaps_ = 0;
};

}  // namespace

Status register_preview_fusion_node(NodeRegistry& registry) {
  return registry.register_node<PreviewFusionNode>();
}

Result<CoalesceFunction> preview_delta_coalesce(std::size_t largest_pooled) {
  BufferPoolOptions options;
  options.name = "scan.preview_coalesce";
  constexpr std::uint32_t kBlocks = 64;
  constexpr unsigned kStepBits = 4;
  // largest / 256, largest / 16, largest, allocated on demand.
  for (unsigned shift = 2 * kStepBits;; shift -= kStepBits) {
    const std::size_t size = largest_pooled >> shift;
    if (size > 0) {
      options.size_classes.push_back(SizeClassOptions{size, kBlocks, 0});
    }
    if (shift == 0) {
      break;
    }
  }
  FE_ASSIGN_OR_RETURN(BufferPool pool, BufferPool::create(std::move(options)));
  return CoalesceFunction([pool = std::move(pool), largest_pooled](
                              const Packet& queued, const Packet& incoming) -> Result<Packet> {
    if (queued.payload_count() != 1 || incoming.payload_count() != 1) {
      return invalid_argument_error("preview_delta packets must have one payload");
    }
    const BufferView& q = queued.payload(0);
    const BufferView& in = incoming.payload(0);
    FE_ASSIGN_OR_RETURN(
        const std::vector<std::uint8_t> merged,
        merge_preview_deltas(detail::bytes_of(q), q.length(), detail::bytes_of(in), in.length()));
    BufferPool oversized;
    if (merged.size() > largest_pooled) {
      // Rare (a long consumer stall): a pool of one buffer of this size, which lives as long as
      // the buffer does.
      BufferPoolOptions one;
      one.name = "scan.preview_coalesce_oversized";
      one.size_classes.push_back(SizeClassOptions{merged.size(), 1, 0});
      FE_ASSIGN_OR_RETURN(oversized, BufferPool::create(std::move(one)));
    }
    const BufferPool& source = oversized.valid() ? oversized : pool;
    FE_ASSIGN_OR_RETURN(WritableLease lease, source.acquire(merged.size()));
    std::memcpy(lease.data(), merged.data(), merged.size());
    Packet packet;
    packet.header() = incoming.header();
    FE_RETURN_IF_ERROR(packet.add_payload(BufferView(std::move(lease).publish())));
    return packet;
  });
}

}  // namespace detail

Result<CoalesceFunction> preview_delta_coalesce() {
  return detail::preview_delta_coalesce(std::size_t{256} << 20U);
}

}  // namespace fe::scanner
