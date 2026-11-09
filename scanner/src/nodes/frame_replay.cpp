// scan.frame_replay: pre-rendered frames replayed at a camera's frame rate
// (flowengine_scanner/nodes.h).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/config.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/source.h"
#include "flowengine/status.h"

#include "flowengine_scanner/ground_truth.h"
#include "flowengine_scanner/image.h"
#include "flowengine_scanner/nodes.h"
#include "node_support.h"

namespace fe::scanner::detail {
namespace {

constexpr double kNsPerSecond = 1e9;
// Longest single wait for the next capture, so a cancel is noticed promptly.
constexpr std::int64_t kMaxWaitNs = 20'000'000;
constexpr std::int64_t kMaxFrames = 1'000'000;
constexpr std::int64_t kMaxRing = 4096;

std::int64_t steady_now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

bool file_exists(const std::string& path) {
  std::error_code error;
  return std::filesystem::is_regular_file(path, error) && !error;
}

struct ReplayFrame {
  BufferView left;
  BufferView right;
  BufferView truth;
};

class FrameReplay final : public Node {
 public:
  static NodeDescriptor descriptor() {
    NodeDescriptor d;
    d.type_id = std::string(kFrameReplayType);
    d.display_name = "Replayed stereo frames";
    d.version = {1, 0, 0};
    d.implementation_version = "scanner-p3";
    d.concurrency = Concurrency::dedicated_thread();
    d.state = StateKind::Stateless;
    d.source_recovery = SourceRecovery::NotRecoverable;
    d.may_block = true;
    d.outputs.push_back(PortDescriptor::of("frames", std::string(kFramesDataType)));
    d.params.push_back(string_param("directory", "", ParamCategory::Initialization,
                                    "Directory of fe_scan_sim frames (required)."));
    d.params.push_back(double_param("fps", 120, {1e-3, 1e5}, ParamCategory::Run,
                                    "Capture rate of the virtual camera."));
    d.params.push_back(int_param("frames", 0, {0, static_cast<double>(kMaxFrames)},
                                 ParamCategory::Initialization,
                                 "Frames to load (0 = every frame of the directory)."));
    d.params.push_back(int_param("loops", 1, {1, 1e6}, ParamCategory::Run,
                                 "Times the loaded frames are replayed."));
    d.params.push_back(int_param("ring", 4, {1, static_cast<double>(kMaxRing)}, ParamCategory::Run,
                                 "Captured frames that may wait for emission."));
    OperationDescriptor stats;
    stats.id = std::string(kReplayStatsOperation);
    stats.display_name = "Replay counters";
    stats.help = "Frames captured, emitted and dropped (ring overflow) in this or the last run.";
    stats.idempotent = true;
    stats.mode = OperationMode::Sync;
    stats.result_type = "counts";
    d.operations.push_back(std::move(stats));
    return d;
  }

  Status configure(const NodeConfig& config) override {
    directory_ = value_or<std::string>(config.values, "directory", "");
    if (directory_.empty()) {
      return invalid_argument_error("scan.frame_replay: parameter directory is required");
    }
    fps_ = value_or<double>(config.values, "fps", fps_);
    limit_ = static_cast<std::uint64_t>(value_or<std::int64_t>(config.values, "frames", 0));
    loops_ = static_cast<std::uint64_t>(value_or<std::int64_t>(config.values, "loops", 1));
    ring_ = static_cast<std::uint64_t>(value_or<std::int64_t>(config.values, "ring", 4));
    return {};
  }

  Status prepare(LifecycleContext& ctx) override {
    std::vector<GrayImage> lefts;
    std::vector<GrayImage> rights;
    std::vector<std::vector<std::uint8_t>> truths;
    FE_RETURN_IF_ERROR(load(lefts, rights, truths));
    width_ = lefts[0].width();
    height_ = lefts[0].height();
    const std::size_t image_bytes = lefts[0].size_bytes();
    std::size_t truth_bytes = 0;
    for (const std::vector<std::uint8_t>& t : truths) {
      truth_bytes = std::max(truth_bytes, t.size());
    }
    const auto n = static_cast<std::uint32_t>(lefts.size());
    BufferPoolOptions options;
    options.name = std::string(ctx.instance_id()) + ".frames";
    options.hooks = ctx.hooks();
    // A truth payload no larger than an image takes the image class (the smallest that fits).
    options.size_classes.push_back(SizeClassOptions{image_bytes, 3 * n, 0});
    if (truth_bytes > image_bytes) {
      options.size_classes.push_back(SizeClassOptions{truth_bytes, n, 0});
    }
    FE_ASSIGN_OR_RETURN(BufferPool pool, BufferPool::create(std::move(options)));
    frames_.clear();
    frames_.reserve(lefts.size());
    for (std::size_t i = 0; i < lefts.size(); ++i) {
      ReplayFrame f;
      FE_ASSIGN_OR_RETURN(f.left, copy_in(pool, lefts[i].data(), image_bytes));
      FE_ASSIGN_OR_RETURN(f.right, copy_in(pool, rights[i].data(), image_bytes));
      if (!truths.empty()) {
        FE_ASSIGN_OR_RETURN(f.truth, copy_in(pool, truths[i].data(), truths[i].size()));
      }
      frames_.push_back(std::move(f));
    }
    return {};
  }

  Status start(LifecycleContext& /*ctx*/) override {
    started_ = false;
    t0_ns_ = 0;
    next_ = 0;
    captured_.store(0);
    emitted_.store(0);
    dropped_.store(0);
    total_ = frames_.size() * loops_;
    return {};
  }

  Status process(ProcessContext& ctx) override {
    if (ctx.cancelled()) {
      ctx.source_done();
      return {};
    }
    std::int64_t now = steady_now_ns();
    if (!started_) {
      started_ = true;
      t0_ns_ = now;
    }
    capture(now);
    if (next_ >= captured_.load() && captured_.load() < total_) {
      // Nothing waits: sleep until the next capture (bounded, so a cancel is noticed).
      const std::int64_t wake = capture_time_ns(captured_.load());
      const std::int64_t wait = std::min(wake - now, kMaxWaitNs);
      if (wait > 0) {
        std::this_thread::sleep_for(std::chrono::nanoseconds(wait));
      }
      now = steady_now_ns();
      capture(now);
    }
    if (next_ < captured_.load()) {
      FE_RETURN_IF_ERROR(emit_frame(ctx, next_));
      ++next_;
      emitted_.fetch_add(1);
    }
    SourcePosition position;
    position.offset = captured_.load();
    position.total = total_;
    FE_RETURN_IF_ERROR(ctx.report_position(position));
    if (next_ >= total_) {
      ctx.source_done();
    }
    return {};
  }

  Status invoke(OperationContext& ctx) override {
    if (ctx.operation() != kReplayStatsOperation) {
      return Node::invoke(ctx);
    }
    ctx.set_result("captured", static_cast<std::int64_t>(captured_.load()));
    ctx.set_result("emitted", static_cast<std::int64_t>(emitted_.load()));
    ctx.set_result("dropped", static_cast<std::int64_t>(dropped_.load()));
    return {};
  }

 private:
  // Reads the frames of directory_ (at most limit_): images, and ground truth only when every
  // frame has it (else `truths` is empty). Fails when there is no frame or sizes differ.
  Status load(std::vector<GrayImage>& lefts, std::vector<GrayImage>& rights,
              std::vector<std::vector<std::uint8_t>>& truths) const {
    bool all_truth = true;
    for (std::uint64_t i = 0; limit_ == 0 || i < limit_; ++i) {
      const std::string left_path = frame_file_name(directory_, "left", i);
      if (!file_exists(left_path)) {
        break;
      }
      FE_ASSIGN_OR_RETURN(GrayImage left, read_pgm(left_path));
      FE_ASSIGN_OR_RETURN(GrayImage right, read_pgm(frame_file_name(directory_, "right", i)));
      const GrayImage& first = lefts.empty() ? left : lefts[0];
      if (left.width() != right.width() || left.height() != right.height() ||
          left.width() != first.width() || left.height() != first.height()) {
        return invalid_argument_error("scan.frame_replay: frame " + std::to_string(i) +
                                      " differs in size from frame 0");
      }
      const std::string truth_path = frame_file_name(directory_, "truth", i);
      all_truth = all_truth && file_exists(truth_path);
      if (all_truth) {
        FE_ASSIGN_OR_RETURN(std::vector<std::uint8_t> truth, read_file(truth_path));
        truths.push_back(std::move(truth));
      } else {
        truths.clear();
      }
      lefts.push_back(std::move(left));
      rights.push_back(std::move(right));
    }
    if (lefts.empty()) {
      return failed_precondition_error("scan.frame_replay: no frames in '" + directory_ +
                                       "' (expected " + frame_file_name(directory_, "left", 0) +
                                       ")");
    }
    return {};
  }

  static Result<BufferView> copy_in(const BufferPool& pool, const std::uint8_t* data,
                                    std::size_t size) {
    FE_ASSIGN_OR_RETURN(WritableLease lease, pool.acquire(size));
    std::memcpy(lease.data(), data, size);
    return BufferView(std::move(lease).publish());
  }

  std::int64_t capture_time_ns(std::uint64_t k) const {
    return t0_ns_ + std::llround(static_cast<double>(k) * kNsPerSecond / fps_);
  }

  // Captures every frame due by `now` into the ring, overwriting (dropping) the oldest
  // waiting frames when it is full.
  void capture(std::int64_t now) {
    const double elapsed = static_cast<double>(now - t0_ns_) * fps_ / kNsPerSecond;
    const auto due = std::min<std::uint64_t>(
        total_, static_cast<std::uint64_t>(std::floor(std::max(0.0, elapsed))) + 1);
    const std::uint64_t captured = captured_.load();
    if (due <= captured) {
      return;
    }
    if (due - next_ > ring_) {
      const std::uint64_t oldest = due - ring_;
      dropped_.fetch_add(oldest - next_);
      next_ = oldest;
    }
    captured_.store(due);
  }

  Status emit_frame(ProcessContext& ctx, std::uint64_t k) {
    const ReplayFrame& f = frames_[k % frames_.size()];
    Packet packet;
    packet.header().sequence = k;
    packet.header().event_time_ns = capture_time_ns(k);
    Metadata& metadata = packet.metadata();
    FE_RETURN_IF_ERROR(metadata.set_int(kWidthKey, width_));
    FE_RETURN_IF_ERROR(metadata.set_int(kHeightKey, height_));
    FE_RETURN_IF_ERROR(metadata.set_int(kStrideKey, width_));
    FE_RETURN_IF_ERROR(packet.add_payload(f.left));
    FE_RETURN_IF_ERROR(packet.add_payload(f.right));
    if (f.truth.valid()) {
      FE_RETURN_IF_ERROR(packet.add_payload(f.truth));
    }
    return ctx.emit(0, std::move(packet));
  }

  std::string directory_;
  double fps_ = 120;
  std::uint64_t limit_ = 0;
  std::uint64_t loops_ = 1;
  std::uint64_t ring_ = 4;
  std::vector<ReplayFrame> frames_;
  std::int64_t width_ = 0;
  std::int64_t height_ = 0;
  // Run state (the source's thread only, except the counters the stats operation reads).
  bool started_ = false;
  std::int64_t t0_ns_ = 0;
  std::uint64_t total_ = 0;
  std::uint64_t next_ = 0;
  std::atomic<std::uint64_t> captured_{0};
  std::atomic<std::uint64_t> emitted_{0};
  std::atomic<std::uint64_t> dropped_{0};
};

}  // namespace

Status register_frame_replay_node(NodeRegistry& registry) {
  return registry.register_node<FrameReplay>();
}

}  // namespace fe::scanner::detail
