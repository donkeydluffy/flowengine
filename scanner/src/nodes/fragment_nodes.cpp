// scan.fragment_fusion and scan.fragment_store (flowengine_scanner/nodes.h).
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/config.h"
#include "flowengine/node.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/phase_context.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

#include "flowengine_scanner/fragments.h"
#include "flowengine_scanner/nodes.h"
#include "flowengine_scanner/payloads.h"
#include "node_support.h"

namespace fe::scanner::detail {
namespace {

constexpr std::int64_t kNsPerMs = 1'000'000;

const std::uint8_t* bytes_of(const BufferView& view) {
  return reinterpret_cast<const std::uint8_t*>(view.data());  // NOLINT(*-reinterpret-cast)
}

class FragmentFusionNode final : public Node {
 public:
  static NodeDescriptor descriptor() {
    const FragmentOptions defaults;
    NodeDescriptor d;
    d.type_id = std::string(kFragmentFusionType);
    d.display_name = "Fragment fusion";
    d.version = {1, 0, 0};
    d.implementation_version = "scanner-p5";
    d.concurrency = Concurrency::instance_serial();
    d.state = StateKind::RunScoped;
    d.inputs.push_back(PortDescriptor::of("posed_frame", std::string(kPosedFrameDataType)));
    d.outputs.push_back(PortDescriptor::of("fragment", std::string(kFragmentDataType)));
    d.params.push_back(double_param("voxel_mm", defaults.voxel_mm,
                                    {kMinOutputVoxelMm, kMaxOutputVoxelMm}, ParamCategory::Run,
                                    "Output point spacing (mm): 0.5, 0.2 or 0.1."));
    d.params.push_back(double_param("min_marker_overlap", defaults.min_marker_overlap, {0, 1},
                                    ParamCategory::Run,
                                    "Jaccard overlap of a frame's inlier markers with the "
                                    "fragment's first frame below which a new fragment starts."));
    d.params.push_back(int_param("max_duration_ms", defaults.max_duration_ns / kNsPerMs,
                                 {1, 3'600'000}, ParamCategory::Run,
                                 "A fragment spans at most this much event time (ms)."));
    d.params.push_back(int_param("max_voxels", static_cast<std::int64_t>(defaults.max_voxels),
                                 {1, 1 << 24}, ParamCategory::Run,
                                 "A fragment closes once it holds this many voxels."));
    d.params.push_back(int_param("blocks_per_frame", kDefaultBlocksPerFrame, {1, 1 << 20},
                                 ParamCategory::Run,
                                 "Grid blocks of a closed fragment encoded per input frame."));
    return d;
  }

  Status configure(const NodeConfig& config) override {
    options_.voxel_mm = value_or<double>(config.values, "voxel_mm", options_.voxel_mm);
    options_.min_marker_overlap =
        value_or<double>(config.values, "min_marker_overlap", options_.min_marker_overlap);
    options_.max_duration_ns = value_or<std::int64_t>(config.values, "max_duration_ms",
                                                      options_.max_duration_ns / kNsPerMs) *
                               kNsPerMs;
    options_.max_voxels = static_cast<std::size_t>(value_or<std::int64_t>(
        config.values, "max_voxels", static_cast<std::int64_t>(options_.max_voxels)));
    blocks_per_frame_ = static_cast<std::size_t>(
        value_or<std::int64_t>(config.values, "blocks_per_frame", kDefaultBlocksPerFrame));
    return validate_fragment_options(options_);
  }

  Status prepare(LifecycleContext& ctx) override {
    FE_ASSIGN_OR_RETURN(payloads_, make_payload_pool(ctx, "fragment"));
    return {};
  }

  // RunScoped: every run starts without fragments; the open one is emitted by flush().
  Status start(LifecycleContext& /*ctx*/) override {
    fusion_ = FragmentFusion(options_);
    last_ = Packet();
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
    fusion_.add(frame, packet->header().event_time_ns);
    last_.header().sequence = packet->header().sequence;
    last_.header().event_time_ns = packet->header().event_time_ns;
    last_.header().stream_key = packet->header().stream_key;
    return emit_finished(ctx, blocks_per_frame_);
  }

  Status flush(ProcessContext& ctx) override {
    fusion_.close();
    return emit_finished(ctx, std::numeric_limits<std::size_t>::max());
  }

 private:
  static constexpr std::int64_t kDefaultBlocksPerFrame = 256;

  // Emits every fragment finish_step() completes; the packets carry the sequence, event time
  // and stream key of the last input frame.
  Status emit_finished(ProcessContext& ctx, std::size_t max_blocks) {
    while (fusion_.finish_step(max_blocks, fragment_)) {
      FE_RETURN_IF_ERROR(emit_payload(ctx, 0, last_, payloads_, encode_fragment(fragment_)));
    }
    return {};
  }

  FragmentOptions options_;
  std::size_t blocks_per_frame_ = kDefaultBlocksPerFrame;
  BufferPool payloads_;
  FragmentFusion fusion_;
  Fragment fragment_;
  Packet last_;
};

class FragmentStoreNode final : public Node {
 public:
  static NodeDescriptor descriptor() {
    NodeDescriptor d;
    d.type_id = std::string(kFragmentStoreType);
    d.display_name = "Fragment store";
    d.version = {1, 0, 0};
    d.implementation_version = "scanner-p5";
    d.concurrency = Concurrency::instance_serial();
    d.state = StateKind::Persistent;
    d.repeatable = false;
    d.inputs.push_back(PortDescriptor::of("fragment", std::string(kFragmentDataType)));
    d.params.push_back(string_param("path", "", ParamCategory::Run,
                                    "Store file used when the phase declares no "
                                    "\"fragment_store\" file artifact."));
    OperationDescriptor stats;
    stats.id = std::string(kFragmentStoreStatsOperation);
    stats.display_name = "Fragment store statistics";
    stats.help = "Fragments, records and bytes written by this run (or the last one).";
    stats.mode = OperationMode::Sync;
    stats.idempotent = true;
    stats.result_type = "fragment_store";
    d.operations.push_back(std::move(stats));
    return d;
  }

  Status configure(const NodeConfig& config) override {
    path_param_ = value_or<std::string>(config.values, "path", "");
    return {};
  }

  // A store cannot resume: its file belonged to the run that wrote it.
  Status initialize_state(InitializeStateContext& ctx) override {
    if (ctx.restoring()) {
      return failed_precondition_error(
          "fragment_store: restoring a checkpoint is not supported (a store file belongs to "
          "the run that wrote it)");
    }
    return {};
  }

  // Opens the store: the "fragment_store" file artifact of the phase (published by the
  // Finalize freeze), else the file `path`.
  Status start(LifecycleContext& ctx) override {
    PhaseContext phase = ctx.phase();
    std::string path;
    artifact_ = false;
    if (phase.valid()) {
      Result<std::string> temp = phase.create_file_artifact(kFragmentStoreArtifact);
      if (temp.ok()) {
        path = *temp;
        artifact_ = true;
      } else if (temp.status().code() != StatusCode::NotFound) {
        return temp.status();
      }
    }
    if (!artifact_) {
      if (path_param_.empty()) {
        return failed_precondition_error(
            "fragment_store: no \"fragment_store\" file artifact declared and no path set");
      }
      path = path_param_;
    }
    const std::scoped_lock lock(mutex_);
    records_ = 0;
    return writer_.open(path);
  }

  Status process(ProcessContext& ctx) override {
    const Packet* packet = ctx.input(0);
    if (packet == nullptr) {
      return {};
    }
    if (packet->payload_count() != 1) {
      return invalid_argument_error("fragment packet must have one payload");
    }
    const BufferView& view = packet->payload(0);
    const std::scoped_lock lock(mutex_);
    FE_RETURN_IF_ERROR(writer_.append(bytes_of(view), view.length()));
    records_ += writer_.index().back().records;
    return {};
  }

  // Freeze, phase 1: the index and footer are written and the file is synced; the store is
  // complete before anything is exported.
  Status prepare_freeze(FreezeContext& /*ctx*/) override {
    const std::scoped_lock lock(mutex_);
    if (!writer_.is_open() && !writer_.finished()) {
      return failed_precondition_error("fragment_store: no open store to freeze");
    }
    return writer_.finished() ? Status() : writer_.finish();
  }

  // The state record: fragment count, bytes and the checksum of the last index entry, enough
  // to recognise the store file the snapshot belongs to.
  Status snapshot(SnapshotContext& ctx) override {
    StateBlob blob(3 * sizeof(std::uint64_t));
    std::array<std::uint64_t, 3> values{};
    {
      const std::scoped_lock lock(mutex_);
      values[0] = writer_.index().size();
      values[1] = writer_.bytes();
      values[2] = writer_.index().empty() ? 0 : writer_.index().back().checksum;
    }
    for (std::size_t i = 0; i < 3; ++i) {
      for (std::size_t b = 0; b < sizeof(std::uint64_t); ++b) {
        blob[(i * sizeof(std::uint64_t)) + b] =
            static_cast<std::uint8_t>((values[i] >> (8U * b)) & 0xFFU);
      }
    }
    return ctx.write_state("store", blob);
  }

  Status export_artifact(ArtifactContext& ctx) override {
    if (!artifact_) {
      return {};
    }
    return ctx.phase().publish_file_artifact(kFragmentStoreArtifact);
  }

  // Without a freeze an artifact store is left unfinished (the engine deletes the temporary
  // file of an unpublished artifact); a `path` store is finished so that it can be opened.
  Status stop(LifecycleContext& /*ctx*/, StopMode mode) override {
    const std::scoped_lock lock(mutex_);
    if (!writer_.is_open()) {
      return {};
    }
    if (artifact_ || mode != StopMode::Graceful) {
      writer_.abandon();
      return {};
    }
    return writer_.finish();
  }

  Status invoke(OperationContext& ctx) override {
    if (ctx.operation() != kFragmentStoreStatsOperation) {
      return Node::invoke(ctx);
    }
    const std::scoped_lock lock(mutex_);
    ctx.set_result("fragments", static_cast<std::int64_t>(writer_.index().size()));
    ctx.set_result("records", static_cast<std::int64_t>(records_));
    ctx.set_result("bytes", static_cast<std::int64_t>(writer_.bytes()));
    return {};
  }

 private:
  std::string path_param_;
  bool artifact_ = false;
  // Guards the writer: invoke() runs concurrently with process().
  std::mutex mutex_;
  FragmentStoreWriter writer_;
  std::uint64_t records_ = 0;
};

}  // namespace

Status register_fragment_nodes(NodeRegistry& registry) {
  FE_RETURN_IF_ERROR(registry.register_node<FragmentFusionNode>());
  return registry.register_node<FragmentStoreNode>();
}

}  // namespace fe::scanner::detail
