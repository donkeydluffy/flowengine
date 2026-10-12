// flowengine-soak: long-run stability of a representative real-time graph (NFR-STAB-001,
// NFR-STAB-003, PRD §24.1 #20). See docs/benchmarking.md.
//
// The graph runs as a ContinuousStream: two paced cameras with pooled payloads and an IMU
// feed a fusion node with three Input Groups (ExactKey stereo pairs, NearestTimestamp IMU,
// LatestBefore calibration from a slow source); the stereo frames fan out to a reading sink,
// a LatestOnly preview and (optionally) a plugin node; poses feed a Checkpointable
// accumulator with a Hot parameter. While it runs the tool takes periodic checkpoints
// (keeping the last two), commits Hot config changes, drains an event subscription,
// records the frames into a bounded pre-record ring and triggers it periodically (with
// fe_recording), and samples process resources, pools, queues and drop counters.
//
// Exit codes: 0 every check passed, 1 a check failed (growth, bounds, run or operation
// failures), 2 usage or setup errors.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/graph.h"
#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/state.h"
#include "flowengine/status.h"
#include "flowengine/version.h"

#include "args.h"
#include "growth.h"
#include "nodes.h"
#include "platform/build_info.h"
#include "platform/process_stats.h"
#include "report.h"

#ifdef FE_PERF_WITH_PLUGINS
#include "flowengine/plugin_loader.h"
#endif
#ifdef FE_PERF_WITH_RECORDING
#include "flowengine/recording/recording.h"
#endif

namespace {

namespace fs = std::filesystem;
using fe::perf::Args;
using fe::perf::GrowthCriteria;
using fe::perf::GrowthResult;
using fe::perf::Report;

constexpr int kPass = 0;
constexpr int kFail = 1;
constexpr int kUsage = 2;
constexpr double kMiB = 1024.0 * 1024.0;
constexpr std::int64_t kNsPerSecond = 1'000'000'000;
constexpr std::int64_t kNsPerMs = 1'000'000;
constexpr std::size_t kCheckpointsKept = 2;

constexpr std::string_view kUsageText = R"(usage: flowengine-soak [options]

Runs a representative real-time graph for --duration seconds, samples process resources and
checks that nothing keeps growing after the warm-up (docs/benchmarking.md).

run:
  --duration <s>              run time (default 600)
  --interval <s>              sampling interval (default max(1, duration/4096))
  --warmup <s>                samples before this are not judged (default 10% of the
                              duration, clamped to [2, 1800])
  --camera-rate <hz>          camera frame rate (default 60)
  --imu-rate <hz>             IMU sample rate (default 240)
  --payload-kib <n>           camera payload size (default 256)
  --pool-frames <n>           pooled payload blocks per camera (default 64)
  --workers <n>               workers of the default domain (default 4)
  --checkpoint-interval <s>   checkpoint period, 0 = none (default 30)
  --config-interval <s>       Hot config commit period, 0 = none (default 5)
  --trigger-interval <s>      recording trigger period, 0 = none (default 60)
  --no-record                 no recording (default: record when built with fe_recording)
  --record-dir <dir>          recording directory (default: a new temporary one, removed
                              afterwards); must not hold a recording
  --record-max-mib <n>        recording capacity, oldest segments dropped (default 128)
  --plugin <library>          loads a dynamic plugin and inserts --plugin-node into the
                              frame branch (FE_WITH_PLUGINS)
  --plugin-node <type>        plugin node type with ports in/out (default example.checksum)

output:
  --report <file>             report (JSON, or CSV without fe_text; default
                              flowengine-soak-report.json / .csv)
  --samples <file.csv>        every sample, appended while the run goes on
  --label <text>              hardware label written into the report

pass criteria (see docs/benchmarking.md; defaults in parentheses):
  --max-rss-growth-mib <n> (64)   --max-rss-slope-mib-h <n> (4)   --rss-floor-mib <n> (8)
  --max-handle-growth <n> (8)     --max-handle-slope-h <n> (1)    --handle-floor <n> (2)
  --max-thread-growth <n> (4)     --max-thread-slope-h <n> (1)    --thread-floor <n> (2)

exit codes: 0 pass, 1 fail, 2 usage or setup error.
)";

// ---- Graph-specific node types ----

constexpr std::string_view kFusion = "soak.fusion";
constexpr std::string_view kAccumulator = "soak.accumulator";

struct SoakCounters {
  std::atomic<std::uint64_t> stereo{0};
  std::atomic<std::uint64_t> poses{0};
  std::atomic<std::uint64_t> calibrated{0};
  std::atomic<std::uint64_t> accumulated{0};
  std::atomic<std::uint64_t> restores{0};
};

fe::InputGroupDescriptor group(std::string id, std::vector<std::string> ports,
                               fe::InputGroupConfig config) {
  fe::InputGroupDescriptor descriptor;
  descriptor.id = std::move(id);
  descriptor.ports = std::move(ports);
  descriptor.matchers = {config.matcher};
  descriptor.defaults = std::move(config);
  return descriptor;
}

// Three Input Groups over six ports; incomplete matches are dropped after a timeout so a
// camera that dropped a frame never holds the others back (NFR-STAB-003).
class Fusion final : public fe::Node {
 public:
  explicit Fusion(std::shared_ptr<SoakCounters> counters) : counters_(std::move(counters)) {}

  static fe::NodeDescriptor descriptor(std::int64_t imu_period_ns) {
    fe::NodeDescriptor d;
    d.type_id = std::string(kFusion);
    d.display_name = "Fusion";
    d.version = {1, 0, 0};
    for (const char* port : {"left", "right", "pose_frame", "imu", "calib_frame", "calib"}) {
      d.inputs.push_back(fe::PortDescriptor::of(port));
    }
    d.outputs.push_back(fe::PortDescriptor::of("frames"));
    d.outputs.push_back(fe::PortDescriptor::of("poses"));
    fe::InputGroupConfig stereo = fe::InputGroupConfig::exact_key({fe::PacketField::sequence()});
    stereo.missing = fe::MissingPolicy::DropIncomplete;
    stereo.timeout_ns = 200 * kNsPerMs;
    stereo.max_packets = 32;
    fe::InputGroupConfig pose = fe::InputGroupConfig::nearest_timestamp(
        "pose_frame", std::max<std::int64_t>(imu_period_ns / 2, 1));
    pose.missing = fe::MissingPolicy::DropIncomplete;
    pose.timeout_ns = 200 * kNsPerMs;
    pose.max_packets = 64;
    pose.overflow = fe::OverflowPolicy::DropOldest;
    fe::InputGroupConfig calib = fe::InputGroupConfig::latest_before("calib_frame");
    calib.missing = fe::MissingPolicy::DropIncomplete;
    calib.timeout_ns = 500 * kNsPerMs;
    calib.max_packets = 64;
    calib.overflow = fe::OverflowPolicy::DropOldest;
    d.input_groups = {group("stereo", {"left", "right"}, std::move(stereo)),
                      group("pose", {"pose_frame", "imu"}, std::move(pose)),
                      group("calibration", {"calib_frame", "calib"}, std::move(calib))};
    return d;
  }

  fe::Status process(fe::ProcessContext& ctx) override {
    fe::Status status;
    switch (ctx.match().group) {
      case 0:  // stereo: forward the left frame, shared (zero copy)
        counters_->stereo.fetch_add(1, std::memory_order_relaxed);
        status = ctx.emit(0, ctx.input_ref(0));
        break;
      case 1: {  // pose: a small packet per frame with its IMU sample
        counters_->poses.fetch_add(1, std::memory_order_relaxed);
        const fe::Packet* frame = ctx.input(2);
        const fe::Packet* imu = ctx.input(3);
        if (frame == nullptr || imu == nullptr) {
          return {};
        }
        fe::Packet pose;
        pose.header().sequence = frame->header().sequence;
        pose.header().event_time_ns = frame->header().event_time_ns;
        FE_RETURN_IF_ERROR(pose.metadata().set_int(
            "imu_dt_ns", imu->header().event_time_ns - frame->header().event_time_ns));
        status = ctx.emit(1, std::move(pose));
        break;
      }
      default:
        counters_->calibrated.fetch_add(1, std::memory_order_relaxed);
        break;
    }
    return status.code() == fe::StatusCode::Cancelled ? fe::Status() : status;
  }

 private:
  std::shared_ptr<SoakCounters> counters_;
};

// Checkpointable running sum with a Hot gain (read per activation from the config snapshot).
class Accumulator final : public fe::Node {
 public:
  explicit Accumulator(std::shared_ptr<SoakCounters> counters) : counters_(std::move(counters)) {}

  static fe::NodeDescriptor descriptor() {
    fe::NodeDescriptor d;
    d.type_id = std::string(kAccumulator);
    d.display_name = "Accumulator";
    d.version = {1, 0, 0};
    d.inputs.push_back(fe::PortDescriptor::of("in"));
    d.outputs.push_back(fe::PortDescriptor::of("out"));
    d.state = fe::StateKind::Checkpointable;
    fe::ParamSpec gain;
    gain.id = "gain";
    gain.type = fe::ParamType::Double;
    gain.default_value = 1.0;
    gain.min = 0.0;
    gain.max = 100.0;
    gain.update_mode = fe::UpdateMode::Hot;
    gain.immediate_safe = true;
    d.params.push_back(std::move(gain));
    return d;
  }

  fe::Status initialize_state(fe::InitializeStateContext& ctx) override {
    if (const fe::StateBlob* blob = ctx.record("sum")) {
      if (blob->size() == sizeof(sum_)) {
        std::copy(blob->begin(), blob->end(), reinterpret_cast<std::uint8_t*>(&sum_));  // NOLINT
        counters_->restores.fetch_add(1);
      }
    }
    return {};
  }

  fe::Status snapshot(fe::SnapshotContext& ctx) override {
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(&sum_);  // NOLINT
    return ctx.write_state("sum", fe::StateBlob(bytes, bytes + sizeof(sum_)));
  }

  fe::Status process(fe::ProcessContext& ctx) override {
    const fe::PacketRef in = ctx.input_ref(0);
    if (!in) {
      return {};
    }
    const auto* gain = ctx.config().values.get<double>("gain");
    sum_ += gain != nullptr ? *gain : 1.0;
    counters_->accumulated.fetch_add(1, std::memory_order_relaxed);
    const fe::Status status = ctx.emit(0, in);
    return status.code() == fe::StatusCode::Cancelled ? fe::Status() : status;
  }

 private:
  std::shared_ptr<SoakCounters> counters_;
  double sum_ = 0.0;
};

// ---- Options ----

struct MetricCriteria {
  GrowthCriteria rss;
  GrowthCriteria handles;
  GrowthCriteria threads;
};

struct Options {
  double duration_s = 600.0;
  double interval_s = 1.0;
  double warmup_s = 60.0;
  double camera_rate = 60.0;
  double imu_rate = 240.0;
  std::size_t payload_bytes = std::size_t{256} << 10U;
  std::uint32_t pool_frames = 64;
  std::uint32_t workers = 4;
  double checkpoint_interval_s = 30.0;
  double config_interval_s = 5.0;
  double trigger_interval_s = 60.0;
  bool record = true;
  std::string record_dir;
  std::uint64_t record_max_bytes = std::uint64_t{128} << 20U;
  std::string plugin;
  std::string plugin_node = "example.checksum";
  std::string report;
  std::string samples;
  std::string label;
  MetricCriteria criteria;
};

std::optional<Options> parse_options(int argc, char** argv, std::string& error) {
  const fe::Result<Args> parsed = Args::parse(argc, argv,
                                              {"--duration",
                                               "--interval",
                                               "--warmup",
                                               "--camera-rate",
                                               "--imu-rate",
                                               "--payload-kib",
                                               "--pool-frames",
                                               "--workers",
                                               "--checkpoint-interval",
                                               "--config-interval",
                                               "--trigger-interval",
                                               "--record-dir",
                                               "--record-max-mib",
                                               "--plugin",
                                               "--plugin-node",
                                               "--report",
                                               "--samples",
                                               "--label",
                                               "--max-rss-growth-mib",
                                               "--max-rss-slope-mib-h",
                                               "--rss-floor-mib",
                                               "--max-handle-growth",
                                               "--max-handle-slope-h",
                                               "--handle-floor",
                                               "--max-thread-growth",
                                               "--max-thread-slope-h",
                                               "--thread-floor"},
                                              {"--no-record", "--help"});
  if (!parsed.ok()) {
    error = parsed.status().message();
    return std::nullopt;
  }
  const Args& args = *parsed;
  if (args.flag("--help")) {
    error = "help";
    return std::nullopt;
  }
  Options o;
  fe::Status status;
  const auto number = [&](std::string_view name, double fallback, double min, double max) {
    fe::Result<double> value = args.number(name, fallback, min, max);
    if (!value.ok() && status.ok()) {
      status = value.status();
    }
    return value.ok() ? *value : fallback;
  };
  const auto count = [&](std::string_view name, std::uint64_t fallback, std::uint64_t min,
                         std::uint64_t max) {
    fe::Result<std::uint64_t> value = args.count(name, fallback, min, max);
    if (!value.ok() && status.ok()) {
      status = value.status();
    }
    return value.ok() ? *value : fallback;
  };
  constexpr double kWeek = 7.0 * 24 * 3600;
  o.duration_s = number("--duration", 600.0, 1.0, kWeek);
  o.interval_s = number("--interval", std::max(1.0, o.duration_s / 4096.0), 0.05, 3600.0);
  o.warmup_s = number("--warmup", std::clamp(o.duration_s * 0.1, 2.0, 1800.0), 0.0, o.duration_s);
  o.camera_rate = number("--camera-rate", 60.0, 1.0, 1000.0);
  o.imu_rate = number("--imu-rate", 240.0, 1.0, 10000.0);
  o.payload_bytes = static_cast<std::size_t>(count("--payload-kib", 256, 1, 65536)) << 10U;
  o.pool_frames = static_cast<std::uint32_t>(count("--pool-frames", 64, 4, 4096));
  o.workers = static_cast<std::uint32_t>(count("--workers", 4, 1, 256));
  o.checkpoint_interval_s = number("--checkpoint-interval", 30.0, 0.0, kWeek);
  o.config_interval_s = number("--config-interval", 5.0, 0.0, kWeek);
  o.trigger_interval_s = number("--trigger-interval", 60.0, 0.0, kWeek);
  o.record = !args.flag("--no-record");
  o.record_dir = args.text("--record-dir");
  o.record_max_bytes = count("--record-max-mib", 128, 16, 1U << 20U) << 20U;
  o.plugin = args.text("--plugin");
  o.plugin_node = args.text("--plugin-node", "example.checksum");
  o.report = args.text(
      "--report", Report::json() ? "flowengine-soak-report.json" : "flowengine-soak-report.csv");
  o.samples = args.text("--samples");
  o.label = args.text("--label", "unlabelled");
  GrowthCriteria& rss = o.criteria.rss;
  rss.max_growth = number("--max-rss-growth-mib", 64.0, 0.0, 1e6) * kMiB;
  rss.max_slope_per_hour = number("--max-rss-slope-mib-h", 4.0, 0.0, 1e6) * kMiB;
  rss.noise_floor = number("--rss-floor-mib", 8.0, 0.0, 1e6) * kMiB;
  GrowthCriteria& handles = o.criteria.handles;
  handles.max_growth = number("--max-handle-growth", 8.0, 0.0, 1e6);
  handles.max_slope_per_hour = number("--max-handle-slope-h", 1.0, 0.0, 1e6);
  handles.noise_floor = number("--handle-floor", 2.0, 0.0, 1e6);
  GrowthCriteria& threads = o.criteria.threads;
  threads.max_growth = number("--max-thread-growth", 4.0, 0.0, 1e6);
  threads.max_slope_per_hour = number("--max-thread-slope-h", 1.0, 0.0, 1e6);
  threads.noise_floor = number("--thread-floor", 2.0, 0.0, 1e6);
  rss.warmup_s = handles.warmup_s = threads.warmup_s = o.warmup_s;
  if (!status.ok()) {
    error = status.message();
    return std::nullopt;
  }
#ifndef FE_PERF_WITH_RECORDING
  if (args.has("--record-dir")) {
    error = "this flowengine-soak was built without recording (FE_WITH_RECORDING=OFF)";
    return std::nullopt;
  }
  o.record = false;
#endif
#ifndef FE_PERF_WITH_PLUGINS
  if (!o.plugin.empty()) {
    error = "this flowengine-soak was built without plugins (FE_WITH_PLUGINS=OFF)";
    return std::nullopt;
  }
#endif
  return o;
}

// ---- Samples ----

// One sampling instant. Process metrics the platform cannot measure stay empty.
struct Sample {
  double t_s = 0.0;
  fe::platform::ProcessStats process;
  std::uint64_t pool_allocated_bytes = 0;
  std::uint64_t pool_in_use_blocks = 0;
  std::uint64_t queue_depth = 0;
  std::uint64_t group_buffered = 0;
  std::uint64_t edge_dropped = 0;
  std::uint64_t source_drops = 0;
  std::uint64_t frames_emitted = 0;
  std::uint64_t sink_packets = 0;
  std::uint64_t events_delivered = 0;
  std::uint64_t events_dropped = 0;
  std::uint64_t recording_dropped = 0;
  std::uint64_t recording_bytes = 0;
};

constexpr std::string_view kSampleColumns =
    "t_s,rss_bytes,peak_rss_bytes,open_handles,threads,pool_allocated_bytes,pool_in_use_blocks,"
    "queue_depth,group_buffered,edge_dropped,source_drops,frames_emitted,sink_packets,"
    "events_delivered,events_dropped,recording_dropped,recording_bytes";

std::string optional_text(const std::optional<std::uint64_t>& value) {
  return value ? std::to_string(*value) : std::string();
}

std::string csv_row(const Sample& s) {
  std::ostringstream row;
  row.imbue(std::locale::classic());
  row << s.t_s << ',' << optional_text(s.process.rss_bytes) << ','
      << optional_text(s.process.peak_rss_bytes) << ',' << optional_text(s.process.open_handles)
      << ',' << optional_text(s.process.threads) << ',' << s.pool_allocated_bytes << ','
      << s.pool_in_use_blocks << ',' << s.queue_depth << ',' << s.group_buffered << ','
      << s.edge_dropped << ',' << s.source_drops << ',' << s.frames_emitted << ',' << s.sink_packets
      << ',' << s.events_delivered << ',' << s.events_dropped << ',' << s.recording_dropped << ','
      << s.recording_bytes;
  return row.str();
}

// Bounds the soak checks at every sample (NFR-STAB-003): queues and group buffers within
// their configured capacity, pools within their block bound.
struct BoundChecks {
  std::uint64_t edge_violations = 0;
  std::uint64_t group_violations = 0;
  std::uint64_t pool_violations = 0;
  // State store keys of pruned checkpoints found after pruning, and the run's keys then.
  std::uint64_t store_violations = 0;
  std::size_t store_keys = 0;
  std::size_t peak_edge_depth = 0;
  std::size_t peak_group_packets = 0;
  std::string first_violation;
};

// ---- The soak ----

class Soak {
 public:
  explicit Soak(Options options) : options_(std::move(options)) {}
  Soak(const Soak&) = delete;
  Soak& operator=(const Soak&) = delete;
  Soak(Soak&&) = delete;
  Soak& operator=(Soak&&) = delete;
  // Tears down what a failed setup left behind (finish() already did on success).
  // NOLINTNEXTLINE(bugprone-exception-escape): an allocation failure may terminate the tool.
  ~Soak() {
    instance_.reset();
    engine_.reset();
    if (subscription_ != nullptr) {
      subscription_->close();
    }
    if (subscriber_.joinable()) {
      subscriber_.join();
    }
#ifdef FE_PERF_WITH_RECORDING
    // After a failed setup the temporary recording is still there (finish() removes it).
    if (recorder_ != nullptr) {
      (void)recorder_->stop();
      recorder_.reset();
      if (remove_recording_) {
        std::error_code ec;
        fs::remove_all(record_dir_, ec);
      }
    }
#endif
  }

  int run() {
    if (const std::optional<int> failed = setup(); failed) {
      return *failed;
    }
    loop();
    finish();
    return analyse();
  }

 private:
  static int setup_error(const std::string& what, const fe::Status& status) {
    std::cerr << "flowengine-soak: " << what << ": " << status.to_string() << "\n";
    return kUsage;
  }

  std::optional<int> setup() {
    fe::Status status = register_types();
    if (!status.ok()) {
      return setup_error("node types", status);
    }
#ifdef FE_PERF_WITH_RECORDING
    if (options_.record) {
      status = create_recorder();
      if (!status.ok()) {
        return setup_error("recording", status);
      }
    }
#endif
    fe::EngineOptions engine_options;
    engine_options.default_domain_workers = options_.workers;
    engine_options.state_store = store_;
#ifdef FE_PERF_WITH_RECORDING
    if (recorder_ != nullptr) {
      engine_options.hooks.packet_tap = recorder_->tap();
    }
#endif
    fe::Result<std::unique_ptr<fe::Engine>> engine = fe::Engine::create(std::move(engine_options));
    if (!engine.ok()) {
      return setup_error("engine", engine.status());
    }
    engine_ = std::move(engine).value();
#ifdef FE_PERF_WITH_RECORDING
    if (recorder_ != nullptr) {
      status = recorder_->attach(*engine_);
      if (!status.ok()) {
        return setup_error("recording attach", status);
      }
    }
#endif
    fe::SubscribeOptions subscribe;
    subscribe.capacity = 256;
    fe::Result<std::unique_ptr<fe::EventSubscription>> subscription =
        engine_->subscribe(std::move(subscribe));
    if (!subscription.ok()) {
      return setup_error("event subscription", subscription.status());
    }
    subscription_ = std::move(subscription).value();
    subscriber_ = std::thread([this] { drain_events(); });

    fe::Result<fe::GraphRevision> graph = build_graph();
    if (!graph.ok()) {
      return setup_error("graph", graph.status());
    }
    fe::Result<std::unique_ptr<fe::GraphInstance>> instance = engine_->instantiate(*graph);
    if (!instance.ok()) {
      return setup_error("instantiate", instance.status());
    }
    instance_ = std::move(instance).value();
    fe::RunOptions run;
    run.mode = fe::RunMode::ContinuousStream;
    status = instance_->start(std::move(run));
    if (!status.ok()) {
      return setup_error("start", status);
    }
    if (!options_.samples.empty()) {
      samples_file_.open(options_.samples, std::ios::trunc);
      if (!samples_file_) {
        return setup_error("samples",
                           {fe::StatusCode::Unavailable, "cannot write " + options_.samples});
      }
      samples_file_ << kSampleColumns << "\n";
    }
    return std::nullopt;
  }

  fe::Status register_types() {
    const auto camera = [&](std::uint64_t key) {
      fe::perf::SourceOptions source;
      source.rate_hz = options_.camera_rate;
      source.payload_bytes = options_.payload_bytes;
      source.pool_blocks = options_.pool_frames;
      source.stream_key = key;
      return source;
    };
    fe::perf::SourceOptions imu;
    imu.rate_hz = options_.imu_rate;
    imu.stream_key = 3;
    fe::perf::SourceOptions calib;
    calib.rate_hz = 10.0;
    calib.stream_key = 4;
    const std::array<std::pair<const char*, fe::perf::SourceOptions>, 4> sources = {
        {{"soak.cam_l", camera(1)},
         {"soak.cam_r", camera(2)},
         {"soak.imu", imu},
         {"soak.calib", calib}}};
    for (const auto& [type, source] : sources) {
      auto stats = std::make_shared<fe::perf::SourceStats>();
      source_stats_.push_back(stats);
      FE_RETURN_IF_ERROR(fe::perf::register_source(registry_, type, source, stats));
    }
    FE_RETURN_IF_ERROR(
        fe::perf::register_sink(registry_, "soak.frame_sink", fe::perf::Touch::Pages, frame_sink_));
    FE_RETURN_IF_ERROR(
        fe::perf::register_sink(registry_, "soak.preview", fe::perf::Touch::Stamp, preview_sink_));
    FE_RETURN_IF_ERROR(
        fe::perf::register_sink(registry_, "soak.pose_sink", fe::perf::Touch::Stamp, pose_sink_));
    const auto imu_period =
        static_cast<std::int64_t>(static_cast<double>(kNsPerSecond) / options_.imu_rate);
    FE_RETURN_IF_ERROR(registry_.register_node(Fusion::descriptor(imu_period), [c = counters_] {
      return std::unique_ptr<fe::Node>(new Fusion(c));
    }));
    FE_RETURN_IF_ERROR(registry_.register_node(Accumulator::descriptor(), [c = counters_] {
      return std::unique_ptr<fe::Node>(new Accumulator(c));
    }));
    return load_plugin();
  }

  // Loads --plugin and checks that it provides --plugin-node.
  fe::Status load_plugin() {
#ifdef FE_PERF_WITH_PLUGINS
    if (!options_.plugin.empty()) {
      loader_ = std::make_unique<fe::PluginLoader>(registry_);
      fe::Result<fe::PluginInfo> info = loader_->load(options_.plugin);
      if (!info.ok()) {
        return info.status();
      }
      if (!registry_.contains(options_.plugin_node)) {
        return {fe::StatusCode::NotFound,
                "plugin '" + info->name + "' has no node type '" + options_.plugin_node + "'"};
      }
    }
#endif
    return {};
  }

#ifdef FE_PERF_WITH_RECORDING
  fe::Status create_recorder() {
    namespace rec = fe::recording;
    if (options_.record_dir.empty()) {
      std::error_code ec;
      const fs::path base = fs::temp_directory_path(ec);
      if (ec) {
        return {fe::StatusCode::Unavailable, "no temporary directory: " + ec.message()};
      }
      const auto stamp = std::chrono::system_clock::now().time_since_epoch().count();
      record_dir_ = (base / ("flowengine-soak-" + std::to_string(stamp))).string();
      remove_recording_ = true;
    } else {
      record_dir_ = options_.record_dir;
    }
    rec::RecordingPolicy policy;
    policy.directory = record_dir_;
    rec::RecordingPoint point;
    point.kind = rec::PointKind::OutputPort;
    point.node = "fusion";
    point.port = "frames";
    point.level = rec::RecordLevel::FullPayload;
    policy.points.push_back(point);
    policy.mode = rec::RecordMode::Triggered;
    // The ring holds payload references: keep it well below the camera pool.
    const std::size_t ring = std::max<std::size_t>(options_.pool_frames / 2, 1);
    policy.trigger.ring_packets = ring;
    policy.trigger.ring_bytes = ring * options_.payload_bytes;
    policy.trigger.pre_window_ns = kNsPerSecond / 2;
    policy.trigger.post_window_ns = kNsPerSecond / 2;
    policy.trigger.on_error_events = false;
    policy.limits.queue_bytes = std::size_t{32} << 20U;
    policy.limits.segment_bytes = std::max<std::uint64_t>(options_.record_max_bytes / 8, 4096);
    policy.limits.max_total_bytes = options_.record_max_bytes;
    policy.limits.disk_full = rec::DiskFullPolicy::DropOldestSegment;
    FE_ASSIGN_OR_RETURN(recorder_, rec::Recorder::create(std::move(policy)));
    return {};
  }
#endif

  fe::Result<fe::GraphRevision> build_graph() const {
    fe::GraphBuilder builder("soak", registry_);
    fe::NodeOptions fusion_options;
    builder.add_node("cam_l", "soak.cam_l")
        .add_node("cam_r", "soak.cam_r")
        .add_node("imu", "soak.imu")
        .add_node("calib", "soak.calib")
        .add_node("fusion", std::string(kFusion))
        .add_node("accumulator", std::string(kAccumulator))
        .add_node("frame_sink", "soak.frame_sink")
        .add_node("preview", "soak.preview")
        .add_node("pose_sink", "soak.pose_sink")
        .connect({"cam_l", "out"}, {"fusion", "left"})
        .connect({"cam_l", "out"}, {"fusion", "pose_frame"})
        .connect({"cam_r", "out"}, {"fusion", "right"})
        .connect({"cam_r", "out"}, {"fusion", "calib_frame"})
        .connect({"imu", "out"}, {"fusion", "imu"})
        .connect({"calib", "out"}, {"fusion", "calib"})
        .connect({"fusion", "frames"}, {"preview", "in"},
                 fe::EdgeOptions::with_policy(fe::QueueFullPolicy::LatestOnly, 1))
        .connect({"fusion", "poses"}, {"accumulator", "in"})
        .connect({"accumulator", "out"}, {"pose_sink", "in"});
    if (options_.plugin.empty()) {
      builder.connect({"fusion", "frames"}, {"frame_sink", "in"});
    } else {
      builder.add_node("plugin", options_.plugin_node)
          .connect({"fusion", "frames"}, {"plugin", "in"})
          .connect({"plugin", "out"}, {"frame_sink", "in"});
    }
    return builder.build();
  }

  void drain_events() {
    while (true) {
      fe::Result<fe::Event> event = subscription_->poll(100 * kNsPerMs);
      if (event.ok()) {
        events_.fetch_add(1, std::memory_order_relaxed);
        if (event->kind == fe::EventKind::Gap) {
          gaps_.fetch_add(1, std::memory_order_relaxed);
        }
      } else if (event.status().code() == fe::StatusCode::Cancelled) {
        return;
      }
    }
  }

  static std::int64_t seconds_ns(double s) {
    return static_cast<std::int64_t>(s * static_cast<double>(kNsPerSecond));
  }

  void loop() {
    start_ns_ = fe::perf::now_ns();
    const std::int64_t end = start_ns_ + seconds_ns(options_.duration_s);
    const std::int64_t interval = seconds_ns(options_.interval_s);
    std::int64_t next_sample = start_ns_;
    std::int64_t next_checkpoint = start_ns_ + seconds_ns(options_.checkpoint_interval_s);
    std::int64_t next_config = start_ns_ + seconds_ns(options_.config_interval_s);
    std::int64_t next_trigger = start_ns_ + seconds_ns(options_.trigger_interval_s);
    std::int64_t next_progress =
        start_ns_ + std::max<std::int64_t>(seconds_ns(options_.duration_s / 10), 10 * kNsPerSecond);
    samples_.reserve(static_cast<std::size_t>(options_.duration_s / options_.interval_s) + 2);
    while (true) {
      const std::int64_t now = fe::perf::now_ns();
      if (now >= next_sample) {
        take_sample(now);
        next_sample += interval;
      }
      if (now >= end) {
        break;
      }
      if (fe::is_terminal(instance_->state())) {
        failures_.push_back("the run ended early in state " +
                            std::string(fe::run_state_name(instance_->state())));
        break;
      }
      if (options_.checkpoint_interval_s > 0.0 && now >= next_checkpoint) {
        checkpoint();
        next_checkpoint += seconds_ns(options_.checkpoint_interval_s);
      }
      if (options_.config_interval_s > 0.0 && now >= next_config) {
        commit_config();
        next_config += seconds_ns(options_.config_interval_s);
      }
#ifdef FE_PERF_WITH_RECORDING
      if (recorder_ != nullptr && options_.trigger_interval_s > 0.0 && now >= next_trigger) {
        if (recorder_->trigger("soak periodic trigger").ok()) {
          ++triggers_;
        }
        next_trigger += seconds_ns(options_.trigger_interval_s);
      }
#endif
      if (now >= next_progress) {
        print_progress(now);
        next_progress +=
            std::max<std::int64_t>(seconds_ns(options_.duration_s / 10), 10 * kNsPerSecond);
      }
      const std::int64_t wake = std::min({next_sample, end, now + (200 * kNsPerMs)});
      std::this_thread::sleep_for(
          std::chrono::nanoseconds(std::max<std::int64_t>(wake - fe::perf::now_ns(), 0)));
    }
    (void)next_trigger;
  }

  void take_sample(std::int64_t now) {
    Sample s;
    s.t_s = static_cast<double>(now - start_ns_) / static_cast<double>(kNsPerSecond);
    s.process = fe::platform::sample_process_stats();
    for (const auto& stats : source_stats_) {
      const fe::BufferPool pool = stats->pool.get();
      if (pool.valid()) {
        const fe::BufferPoolStats pool_stats = pool.stats();
        s.pool_allocated_bytes += pool_stats.allocated_bytes;
        s.pool_in_use_blocks += pool_stats.in_use_blocks;
        if (pool_stats.allocated_blocks > pool_stats.capacity_blocks) {
          note_violation(bounds_.pool_violations, "pool above its block bound");
        }
      }
      s.frames_emitted += stats->emitted.load();
      s.source_drops += stats->late_drops.load() + stats->pool_drops.load();
    }
    for (const fe::EdgeMetrics& edge : instance_->edge_metrics()) {
      s.queue_depth += edge.depth + edge.staged;
      s.edge_dropped += edge.dropped;
      bounds_.peak_edge_depth = std::max(bounds_.peak_edge_depth, edge.depth);
      if (edge.depth > edge.max_packets || edge.staged > edge_staged_bound_) {
        note_violation(bounds_.edge_violations, "edge " + edge.id + " above its capacity");
      }
    }
    for (const fe::InputGroupMetrics& group : instance_->input_group_metrics()) {
      s.group_buffered += group.buffered_packets;
      bounds_.peak_group_packets = std::max(bounds_.peak_group_packets, group.buffered_packets);
      if (group.buffered_packets > group.max_packets) {
        note_violation(bounds_.group_violations,
                       "input group " + group.node + "/" + group.group + " above its bound");
      }
    }
    s.sink_packets = frame_sink_->packets.load() + pose_sink_->packets.load();
    const fe::SubscriptionStats events = subscription_->stats();
    s.events_delivered = events.delivered;
    s.events_dropped = events.dropped + events.sampled_out + events.rate_limited;
#ifdef FE_PERF_WITH_RECORDING
    if (recorder_ != nullptr) {
      const fe::recording::RecorderStats rec = recorder_->stats();
      s.recording_dropped = rec.packets_dropped;
      s.recording_bytes = rec.bytes_written;
    }
#endif
    if (samples_file_.is_open()) {
      samples_file_ << csv_row(s) << "\n" << std::flush;
    }
    samples_.push_back(s);
  }

  void note_violation(std::uint64_t& counter, const std::string& what) {
    if (counter++ == 0 && bounds_.first_violation.empty()) {
      bounds_.first_violation = what;
    }
  }

  void checkpoint() {
    fe::CheckpointRequest request;
    request.name = "soak";
    request.timeout_ns = 10 * kNsPerSecond;
    const fe::Result<fe::CheckpointInfo> info = instance_->checkpoint(request);
    if (!info.ok()) {
      ++checkpoint_failures_;
      last_checkpoint_error_ = info.status().to_string();
      return;
    }
    ++checkpoints_;
    // Keep the newest checkpoints only, or the state store itself would grow.
    checkpoint_locations_.push_back(info->location);
    while (checkpoint_locations_.size() > kCheckpointsKept) {
      const std::string old = checkpoint_locations_.front();
      checkpoint_locations_.erase(checkpoint_locations_.begin());
      remove_checkpoint(old);
      check_store_bound(old);
    }
  }

  // After pruning, every key of the run in the state store must belong to a kept checkpoint
  // (its manifest "/fe.checkpoints/<token>" or records "/checkpoint-<token>"); anything else
  // was left behind by a pruned one.
  void check_store_bound(const std::string& pruned) {
    const std::size_t at = pruned.rfind("/fe.checkpoints/");
    if (at == std::string::npos) {
      return;
    }
    const fe::Result<std::vector<std::string>> keys = store_->list(pruned.substr(0, at));
    if (!keys.ok()) {
      return;
    }
    bounds_.store_keys = keys->size();
    for (const std::string& key : *keys) {
      bool kept = false;
      for (const std::string& location : checkpoint_locations_) {
        const std::string token = location.substr(location.rfind('/') + 1);
        kept = kept || key.find("/fe.checkpoints/" + token) != std::string::npos ||
               key.find("/checkpoint-" + token) != std::string::npos;
      }
      if (!kept) {
        note_violation(bounds_.store_violations,
                       "state store key of a pruned checkpoint left behind: " + key);
      }
    }
  }

  // Removes every record of the checkpoint at `location`
  // ("<run prefix>/fe.checkpoints/<token>"): its manifest there, and the node records
  // ("<node namespace>/checkpoint-<token>/<name>") and Input Group buffers
  // ("<node namespace>/checkpoint-<token>.groups") under the same run prefix.
  void remove_checkpoint(const std::string& location) {
    constexpr std::string_view kManifests = "/fe.checkpoints/";
    const std::size_t at = location.rfind(kManifests);
    if (at == std::string::npos) {
      return;
    }
    const std::string token = location.substr(at + kManifests.size());
    const std::string records = "/checkpoint-" + token + "/";
    const std::string groups = "/checkpoint-" + token + ".groups";
    const fe::Result<std::vector<std::string>> keys = store_->list(location.substr(0, at));
    if (!keys.ok()) {
      return;
    }
    for (const std::string& key : *keys) {
      const bool manifest = key.compare(0, location.size(), location) == 0;
      const bool group_key = key.size() >= groups.size() &&
                             key.compare(key.size() - groups.size(), groups.size(), groups) == 0;
      if (manifest || group_key || key.find(records) != std::string::npos) {
        (void)store_->remove(key);
      }
    }
  }

  void commit_config() {
    fe::ConfigTransaction txn;
    txn.expected_epoch = instance_->config_epoch();
    txn.set["accumulator"].set("gain", static_cast<double>(1 + (config_commits_ % 3)));
    txn.boundary =
        config_commits_ % 2 == 0 ? fe::EffectBoundary::NextPacket : fe::EffectBoundary::Immediate;
    txn.caller = "flowengine-soak";
    const fe::Result<fe::ConfigCommit> commit = instance_->commit_config(txn);
    if (commit.ok()) {
      ++config_commits_;
    } else {
      ++config_failures_;
      last_config_error_ = commit.status().to_string();
    }
  }

  void print_progress(std::int64_t now) const {
    const Sample& s = samples_.back();
    std::cout << "  t=" << (now - start_ns_) / kNsPerSecond << "s rss="
              << (s.process.rss_bytes ? std::to_string(*s.process.rss_bytes >> 20U) + "MiB" : "n/a")
              << " fds/handles=" << optional_text(s.process.open_handles)
              << " threads=" << optional_text(s.process.threads) << " frames=" << s.frames_emitted
              << " checkpoints=" << checkpoints_ << " configs=" << config_commits_ << '\n'
              << std::flush;
  }

  void finish() {
    const fe::Status stopped = instance_->stop(fe::StopRequest::graceful(30 * kNsPerSecond));
    fe::Result<fe::RunResult> result = instance_->wait(60 * kNsPerSecond);
    if (!result.ok()) {
      run_status_ = result.status();
    } else {
      run_status_ = result->status;
      run_state_ = result->state;
    }
    if (!stopped.ok() && run_status_.ok()) {
      run_status_ = stopped;
    }
    instance_.reset();
    engine_.reset();
    subscription_->close();
    if (subscriber_.joinable()) {
      subscriber_.join();
    }
#ifdef FE_PERF_WITH_RECORDING
    if (recorder_ != nullptr) {
      recording_status_ = recorder_->stop();
      recording_stats_ = recorder_->stats();
      recorder_.reset();
      if (remove_recording_) {
        std::error_code ec;
        fs::remove_all(record_dir_, ec);
      }
    }
#endif
    samples_file_.close();
  }

  using Extract = std::optional<std::uint64_t> (*)(const Sample&);

  GrowthResult judge(Report& report, std::string_view name, std::string_view unit,
                     const GrowthCriteria& criteria, Extract extract, double scale) {
    std::vector<double> times;
    std::vector<double> values;
    for (const Sample& s : samples_) {
      if (const std::optional<std::uint64_t> v = extract(s)) {
        times.push_back(s.t_s);
        values.push_back(static_cast<double>(*v) / scale);
      }
    }
    const std::string base = "metrics." + std::string(name);
    report.set(base + ".unit", std::string(unit));
    if (times.empty()) {
      report.set(base + ".supported", false);
      report.set(base + ".verdict", std::string("unsupported"));
      report.append("unsupported", std::string(name));
      return {};
    }
    GrowthCriteria scaled = criteria;
    scaled.max_growth /= scale;
    scaled.max_slope_per_hour /= scale;
    scaled.noise_floor /= scale;
    const GrowthResult r = fe::perf::analyze_growth(times, values, scaled);
    report.set(base + ".supported", true);
    report.set(base + ".samples", static_cast<std::uint64_t>(r.samples));
    report.set(base + ".baseline", r.baseline);
    report.set(base + ".max", r.max);
    report.set(base + ".last", r.last);
    report.set(base + ".growth", r.growth);
    report.set(base + ".slopePerHour", r.slope_per_hour);
    report.set(base + ".projectedRise", r.projected_rise);
    report.set(base + ".residualStddev", r.residual_stddev);
    report.set(base + ".bounds.maxGrowth", scaled.max_growth);
    report.set(base + ".bounds.maxSlopePerHour", scaled.max_slope_per_hour);
    report.set(base + ".bounds.noiseFloor", scaled.noise_floor);
    report.set(base + ".verdict", std::string(r.pass ? "pass" : "fail"));
    if (!r.pass) {
      report.set(base + ".reason", r.reason);
      failures_.push_back(std::string(name) + ": " + r.reason);
    }
    std::cout << "  " << name << " (" << unit << "): baseline " << r.baseline << ", max " << r.max
              << ", growth " << r.growth << " (<= " << scaled.max_growth << "), trend "
              << r.slope_per_hour << "/h (<= " << scaled.max_slope_per_hour << "/h) -> "
              << (r.pass ? "pass" : "FAIL: " + r.reason) << "\n";
    return r;
  }

  int analyse() {
    Report report;
    report.set("schemaVersion", std::int64_t{1});
    report.set("kind", std::string("flowengine.soak-report"));
    report.set("tool.name", std::string("flowengine-soak"));
    report.set("tool.apiVersion", std::to_string(fe::kApiVersionMajor) + "." +
                                      std::to_string(fe::kApiVersionMinor) + "." +
                                      std::to_string(fe::kApiVersionPatch));
    report.set("host.label", options_.label);
    report.set("host.os", std::string(fe::platform::os_name()));
    report.set("host.arch", std::string(fe::platform::arch_name()));
    report.set("host.compiler", fe::platform::compiler_name());
    report.set("host.logicalCpus", static_cast<std::uint64_t>(std::thread::hardware_concurrency()));
    report.set("host.handleKind", std::string(fe::platform::handle_kind()));
    report.set("config.durationS", options_.duration_s);
    report.set("config.intervalS", options_.interval_s);
    report.set("config.warmupS", options_.warmup_s);
    report.set("config.cameraRateHz", options_.camera_rate);
    report.set("config.imuRateHz", options_.imu_rate);
    report.set("config.payloadBytes", static_cast<std::uint64_t>(options_.payload_bytes));
    report.set("config.poolFrames", static_cast<std::uint64_t>(options_.pool_frames));
    report.set("config.workers", static_cast<std::uint64_t>(options_.workers));
    report.set("config.checkpointIntervalS", options_.checkpoint_interval_s);
    report.set("config.configIntervalS", options_.config_interval_s);
    report.set("config.recording", options_.record);
    report.set("config.plugin", options_.plugin.empty() ? std::string() : options_.plugin_node);

    std::cout << "flowengine-soak: " << samples_.size() << " samples over "
              << (samples_.empty() ? 0.0 : samples_.back().t_s) << " s (warm-up "
              << options_.warmup_s << " s), host '" << options_.label << "'\n";
    judge(
        report, "rss", "MiB", options_.criteria.rss,
        [](const Sample& s) { return s.process.rss_bytes; }, kMiB);
    judge(
        report, "openHandles", fe::platform::handle_kind(), options_.criteria.handles,
        [](const Sample& s) { return s.process.open_handles; }, 1.0);
    judge(
        report, "threads", "threads", options_.criteria.threads,
        [](const Sample& s) { return s.process.threads; }, 1.0);

    // Reported, bounded by construction (checked at every sample instead of judged).
    std::uint64_t peak_rss = 0;
    std::uint64_t peak_pool = 0;
    std::uint64_t peak_queue = 0;
    std::uint64_t peak_group = 0;
    for (const Sample& s : samples_) {
      peak_rss = std::max(peak_rss, s.process.peak_rss_bytes.value_or(0));
      peak_pool = std::max(peak_pool, s.pool_allocated_bytes);
      peak_queue = std::max(peak_queue, s.queue_depth);
      peak_group = std::max(peak_group, s.group_buffered);
    }
    const Sample last = samples_.empty() ? Sample{} : samples_.back();
    report.set("observed.peakRssBytes", peak_rss);
    report.set("observed.peakPoolAllocatedBytes", peak_pool);
    report.set("observed.peakQueueDepth", peak_queue);
    report.set("observed.peakEdgeDepth", static_cast<std::uint64_t>(bounds_.peak_edge_depth));
    report.set("observed.peakGroupBuffered", peak_group);
    report.set("observed.framesEmitted", last.frames_emitted);
    report.set("observed.sourceDrops", last.source_drops);
    report.set("observed.edgeDropped", last.edge_dropped);
    report.set("observed.sinkPackets", last.sink_packets);
    report.set("observed.stereoPairs", counters_->stereo.load());
    report.set("observed.poses", counters_->poses.load());
    report.set("observed.calibrated", counters_->calibrated.load());
    report.set("observed.accumulated", counters_->accumulated.load());
    report.set("observed.events.delivered", events_.load());
    report.set("observed.events.gaps", gaps_.load());
    report.set("observed.events.dropped", last.events_dropped);
    report.set("observed.checkpoints", checkpoints_);
    report.set("observed.checkpointFailures", checkpoint_failures_);
    report.set("observed.configCommits", config_commits_);
    report.set("observed.configFailures", config_failures_);
    report.set("bounds.edgeViolations", bounds_.edge_violations);
    report.set("bounds.groupViolations", bounds_.group_violations);
    report.set("bounds.poolViolations", bounds_.pool_violations);
    report.set("bounds.stateStoreViolations", bounds_.store_violations);
    report.set("observed.stateStoreKeys", static_cast<std::uint64_t>(bounds_.store_keys));
#ifdef FE_PERF_WITH_RECORDING
    if (options_.record) {
      report.set("observed.recording.triggers", triggers_);
      report.set("observed.recording.packetsRecorded", recording_stats_.packets_recorded);
      report.set("observed.recording.packetsDropped", recording_stats_.packets_dropped);
      report.set("observed.recording.ringEvicted", recording_stats_.ring_evicted);
      report.set("observed.recording.bytesWritten", recording_stats_.bytes_written);
      report.set("observed.recording.segmentsDeleted", recording_stats_.segments_deleted);
      report.set("observed.recording.status", recording_status_.to_string());
      if (!recording_status_.ok()) {
        failures_.push_back("recording stopped: " + recording_status_.to_string());
      }
    }
#endif
    report.set("run.state", std::string(fe::run_state_name(run_state_)));
    report.set("run.status", run_status_.to_string());

    // Checks other than growth.
    if (!run_status_.ok() || run_state_ != fe::RunState::Completed) {
      failures_.push_back(
          "the run did not complete: " + std::string(fe::run_state_name(run_state_)) + " " +
          run_status_.to_string());
    }
    if (bounds_.edge_violations + bounds_.group_violations + bounds_.pool_violations +
            bounds_.store_violations !=
        0) {
      failures_.push_back("bounded resources exceeded: " + bounds_.first_violation);
    }
    if (checkpoint_failures_ != 0) {
      failures_.push_back(std::to_string(checkpoint_failures_) +
                          " checkpoint(s) failed, last: " + last_checkpoint_error_);
    }
    if (config_failures_ != 0) {
      failures_.push_back(std::to_string(config_failures_) +
                          " config commit(s) failed, last: " + last_config_error_);
    }
    // Data must keep flowing through the second half (a stalled graph grows nothing).
    if (samples_.size() >= 2) {
      const Sample& mid = samples_[samples_.size() / 2];
      if (last.sink_packets <= mid.sink_packets) {
        failures_.emplace_back("no packet reached the sinks in the second half of the run");
      }
    }
    for (const std::string& failure : failures_) {
      report.append("failures", failure);
    }
    const bool pass = failures_.empty();
    report.set("verdict", std::string(pass ? "pass" : "fail"));

    std::cout << "  frames " << last.frames_emitted << " (source drops " << last.source_drops
              << "), sink packets " << last.sink_packets << ", checkpoints " << checkpoints_ << " ("
              << checkpoint_failures_ << " failed), config commits " << config_commits_ << " ("
              << config_failures_ << " failed), events " << events_.load() << " ("
              << last.events_dropped << " dropped)\n"
              << "  bounds: peak edge depth " << bounds_.peak_edge_depth << ", peak group buffer "
              << bounds_.peak_group_packets << ", violations "
              << bounds_.edge_violations + bounds_.group_violations + bounds_.pool_violations +
                     bounds_.store_violations
              << "\n";
    for (const std::string& failure : failures_) {
      std::cout << "  FAIL " << failure << "\n";
    }
    const fe::Status written = report.write(options_.report);
    if (!written.ok()) {
      std::cerr << "flowengine-soak: " << written.to_string() << "\n";
      return kUsage;
    }
    std::cout << "verdict: " << (pass ? "PASS" : "FAIL") << " (report " << options_.report << ")\n";
    return pass ? kPass : kFail;
  }

  Options options_;
  fe::NodeRegistry registry_;
  std::shared_ptr<fe::StateStore> store_ = fe::make_memory_state_store();
  std::shared_ptr<SoakCounters> counters_ = std::make_shared<SoakCounters>();
  std::vector<std::shared_ptr<fe::perf::SourceStats>> source_stats_;
  std::shared_ptr<fe::perf::SinkStats> frame_sink_ = std::make_shared<fe::perf::SinkStats>();
  std::shared_ptr<fe::perf::SinkStats> preview_sink_ = std::make_shared<fe::perf::SinkStats>();
  std::shared_ptr<fe::perf::SinkStats> pose_sink_ = std::make_shared<fe::perf::SinkStats>();
#ifdef FE_PERF_WITH_PLUGINS
  // Declared before the engine: plugin libraries stay loaded until the engine is gone.
  std::unique_ptr<fe::PluginLoader> loader_;
#endif
#ifdef FE_PERF_WITH_RECORDING
  // Declared before the engine, which must not outlive the recorder's tap.
  std::unique_ptr<fe::recording::Recorder> recorder_;
  std::string record_dir_;
  bool remove_recording_ = false;
  std::uint64_t triggers_ = 0;
  fe::Status recording_status_;
  fe::recording::RecorderStats recording_stats_;
#endif
  std::unique_ptr<fe::Engine> engine_;
  std::unique_ptr<fe::EventSubscription> subscription_;
  std::thread subscriber_;
  std::unique_ptr<fe::GraphInstance> instance_;
  std::atomic<std::uint64_t> events_{0};
  std::atomic<std::uint64_t> gaps_{0};

  std::int64_t start_ns_ = 0;
  std::vector<Sample> samples_;
  std::ofstream samples_file_;
  BoundChecks bounds_;
  std::size_t edge_staged_bound_ = fe::EdgeOptions{}.max_staged_packets;
  std::uint64_t checkpoints_ = 0;
  std::uint64_t checkpoint_failures_ = 0;
  std::string last_checkpoint_error_;
  std::vector<std::string> checkpoint_locations_;
  std::uint64_t config_commits_ = 0;
  std::uint64_t config_failures_ = 0;
  std::string last_config_error_;
  fe::Status run_status_;
  fe::RunState run_state_ = fe::RunState::Idle;
  std::vector<std::string> failures_;
};

}  // namespace

// NOLINTNEXTLINE(bugprone-exception-escape): an allocation failure may terminate the tool.
int main(int argc, char** argv) {
  std::string error;
  std::optional<Options> options = parse_options(argc, argv, error);
  if (!options) {
    if (error == "help") {
      std::cout << kUsageText;
      return kPass;
    }
    std::cerr << "flowengine-soak: " << error << "\n" << kUsageText;
    return kUsage;
  }
  Soak soak(std::move(*options));
  return soak.run();
}
