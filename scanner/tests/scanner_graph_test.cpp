// scan.tracking and scan.frame_replay as nodes, and the Main graph (main_graph.h): frame
// order, the source's drop counter, the tracking group's timeout, tracking.reset_map, and the
// preview branch (DropOldest into scan.preview_fusion, Coalesce on the "preview" output).
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/node_test_harness.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "flowengine_scanner/ground_truth.h"
#include "flowengine_scanner/image.h"
#include "flowengine_scanner/main_graph.h"
#include "flowengine_scanner/nodes.h"
#include "flowengine_scanner/payloads.h"
#include "flowengine_scanner/preview.h"
#include "flowengine_scanner/simulator.h"
#include "scanner_eval.h"

namespace {

using fe::scanner::Markers3D;
using fe::scanner::Points3D;
using fe::scanner::PosedFrame;
using fe::scanner::TrackingStatus;

// A unique directory under the system temporary directory, removed on destruction.
class ScratchDir {
 public:
  ScratchDir() {
    static std::atomic<int> counter{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    std::error_code error;
    do {
      path_ = std::filesystem::temp_directory_path() / ("fe-scan-graph-" + std::to_string(stamp) +
                                                        "-" + std::to_string(counter.fetch_add(1)));
    } while (!std::filesystem::create_directory(path_, error) && !error);
    REQUIRE_MESSAGE(!error, error.message());
  }
  ScratchDir(const ScratchDir&) = delete;
  ScratchDir& operator=(const ScratchDir&) = delete;
  ScratchDir(ScratchDir&&) = delete;
  ScratchDir& operator=(ScratchDir&&) = delete;
  ~ScratchDir() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  std::string path() const { return path_.string(); }

 private:
  std::filesystem::path path_;
};

fe::scanner::Simulator make_sim(int width, int height) {
  fe::scanner::SimulatorConfig config;
  config.width = width;
  config.height = height;
  config.fps = 30;
  fe::Result<fe::scanner::Simulator> sim = fe::scanner::Simulator::create(config);
  REQUIRE(sim.ok());
  return std::move(sim).value();
}

// Writes frames [0, count) of `sim` and its calibration like fe_scan_sim.
void write_frames(const fe::scanner::Simulator& sim, const std::string& dir, std::uint64_t count) {
  REQUIRE(fe::scanner::write_file(dir + "/calibration.bin",
                                  fe::scanner::encode_calibration(sim.calibration()))
              .ok());
  fe::scanner::StereoFrame frame;
  for (std::uint64_t i = 0; i < count; ++i) {
    REQUIRE(sim.render(i, frame).ok());
    REQUIRE(fe::scanner::write_pgm(fe::scanner::frame_file_name(dir, "left", i), frame.left).ok());
    REQUIRE(
        fe::scanner::write_pgm(fe::scanner::frame_file_name(dir, "right", i), frame.right).ok());
    REQUIRE(fe::scanner::write_file(fe::scanner::frame_file_name(dir, "truth", i),
                                    fe::scanner::encode_ground_truth(frame.truth))
                .ok());
  }
}

// A packet with one payload holding `bytes`.
fe::Packet bytes_packet(std::uint64_t sequence, const std::vector<std::uint8_t>& bytes) {
  static const fe::BufferPool pool = [] {
    fe::BufferPoolOptions options;
    options.name = "graph-test";
    options.size_classes.push_back({std::size_t{1} << 20U, 4096, 0});
    fe::Result<fe::BufferPool> p = fe::BufferPool::create(std::move(options));
    REQUIRE(p.ok());
    return std::move(p).value();
  }();
  fe::Result<fe::WritableLease> lease = pool.acquire(bytes.size());
  REQUIRE(lease.ok());
  std::copy(bytes.begin(), bytes.end(), reinterpret_cast<std::uint8_t*>(lease->data()));
  fe::Packet packet;
  packet.header().sequence = sequence;
  REQUIRE(packet.add_payload(fe::BufferView(std::move(lease).value().publish())).ok());
  return packet;
}

PosedFrame decode(const fe::Packet& packet) {
  REQUIRE(packet.payload_count() == 1);
  const auto* data = reinterpret_cast<const std::uint8_t*>(packet.payload(0).data());
  fe::Result<PosedFrame> frame = fe::scanner::decode_posed_frame(data, packet.payload(0).length());
  REQUIRE_MESSAGE(frame.ok(), frame.status().to_string());
  return std::move(frame).value();
}

fe::scanner::PreviewDelta decode_delta(const fe::Packet& packet) {
  REQUIRE(packet.payload_count() == 1);
  const auto* data = reinterpret_cast<const std::uint8_t*>(packet.payload(0).data());
  fe::Result<fe::scanner::PreviewDelta> delta =
      fe::scanner::decode_preview_delta(data, packet.payload(0).length());
  REQUIRE_MESSAGE(delta.ok(), delta.status().to_string());
  return std::move(delta).value();
}

// Synthetic tracking inputs: markers from the truth (0.005 mm noise) and a few laser points.
struct TrackingInputs {
  std::vector<fe::Packet> points;
  std::vector<fe::Packet> markers;
  std::vector<std::vector<std::uint8_t>> points_bytes;
};

TrackingInputs tracking_inputs(const fe::scanner::Simulator& sim, std::uint64_t count) {
  TrackingInputs in;
  for (std::uint64_t i = 0; i < count; ++i) {
    Points3D p;
    p.frame = i;
    p.points.push_back({{1.0, 2.0, 300.0 + static_cast<double>(i)}, 3, 0.001});
    in.points_bytes.push_back(fe::scanner::encode_points3d(p));
    in.points.push_back(bytes_packet(i, in.points_bytes.back()));
    in.markers.push_back(bytes_packet(
        i, fe::scanner::encode_markers3d(scan_eval::synthetic_markers(sim, i, i, 0.005, nullptr))));
  }
  return in;
}

fe::NodeRegistry& scanner_registry() {
  static fe::NodeRegistry registry;
  static const bool registered = fe::scanner::register_all(registry).ok();
  REQUIRE(registered);
  return registry;
}

}  // namespace

TEST_CASE("scan.tracking emits one posed frame per matched frame, in order") {
  const fe::scanner::Simulator sim = make_sim(1600, 1200);
  const TrackingInputs in = tracking_inputs(sim, 12);
  fe::Result<fe::NodeTestHarness> harness =
      fe::NodeTestHarness::of(scanner_registry(), fe::scanner::kTrackingType);
  REQUIRE(harness.ok());
  fe::NodeTestCase test;
  test.inputs["points3d"] = in.points;
  test.inputs["markers3d"] = in.markers;

  SUBCASE("every frame") {
    const fe::Result<fe::NodeTestResult> result = harness->run(test);
    REQUIRE_MESSAGE(result.ok(), result.status().to_string());
    const std::vector<fe::PacketRef>& out = result->output("posed_frame");
    REQUIRE(out.size() == 12);
    for (std::size_t i = 0; i < out.size(); ++i) {
      CHECK(out[i]->header().sequence == i);
      const PosedFrame f = decode(*out[i]);
      CHECK(f.pose.frame == i);
      CHECK(f.pose.status == TrackingStatus::Ok);
      CHECK(f.pose.world_epoch == 0);
      CHECK(fe::scanner::encode_points3d(f.points) == in.points_bytes[i]);
      CHECK(f.pose.marker_ids.size() == f.markers.markers.size());
      CHECK(f.pose.inliers >= 4);
    }
  }
  SUBCASE("a frame without its points is dropped at the end of input") {
    test.inputs["points3d"].erase(test.inputs["points3d"].begin() + 5);
    const fe::Result<fe::NodeTestResult> result = harness->run(test);
    REQUIRE_MESSAGE(result.ok(), result.status().to_string());
    const std::vector<fe::PacketRef>& out = result->output("posed_frame");
    REQUIRE(out.size() == 11);
    for (std::size_t i = 0; i < out.size(); ++i) {
      CHECK(out[i]->header().sequence == (i < 5 ? i : i + 1));
    }
    // Frame 6 follows a gap of two: still predicted from frame 4.
    CHECK(decode(*out[5]).pose.status == TrackingStatus::Ok);
  }
  SUBCASE("a malformed points3d payload fails the run") {
    test.inputs["points3d"][3] = bytes_packet(3, {1, 2, 3, 4});
    CHECK_FALSE(harness->run(test).ok());
  }
}

namespace {

// A source that emits its packets on output "out", then waits `end_delay_ms` before it ends.
class PacketSource final : public fe::Node {
 public:
  PacketSource(std::vector<fe::Packet> packets, int end_delay_ms)
      : packets_(std::move(packets)), end_delay_ms_(end_delay_ms) {}

  static fe::NodeDescriptor describe(const std::string& type_id, std::string_view data_type) {
    fe::NodeDescriptor d;
    d.type_id = type_id;
    d.version = {1, 0, 0};
    d.concurrency = fe::Concurrency::dedicated_thread();
    d.may_block = true;
    d.outputs.push_back(fe::PortDescriptor::of("out", std::string(data_type)));
    return d;
  }

  fe::Status start(fe::LifecycleContext& /*ctx*/) override {
    next_ = 0;
    return {};
  }

  fe::Status process(fe::ProcessContext& ctx) override {
    if (next_ < packets_.size()) {
      return ctx.emit(0, packets_[next_++]);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(end_delay_ms_));
    ctx.source_done();
    return {};
  }

 private:
  std::vector<fe::Packet> packets_;
  int end_delay_ms_;
  std::size_t next_ = 0;
};

// Records the sequences (and decoded frames) of the packets it receives on "in"; sleeps
// `delay_ms` per packet.
struct Recorder {
  std::mutex mutex;
  std::vector<std::uint64_t> sequences;
};

class SlowSink final : public fe::Node {
 public:
  SlowSink(Recorder* recorder, int delay_ms) : recorder_(recorder), delay_ms_(delay_ms) {}

  static fe::NodeDescriptor describe(const std::string& type_id, std::string_view data_type) {
    fe::NodeDescriptor d;
    d.type_id = type_id;
    d.version = {1, 0, 0};
    d.may_block = true;
    d.inputs.push_back(fe::PortDescriptor::of("in", std::string(data_type)));
    return d;
  }

  fe::Status process(fe::ProcessContext& ctx) override {
    const fe::Packet* packet = ctx.input(0);
    if (packet == nullptr) {
      return {};
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms_));
    const std::scoped_lock lock(recorder_->mutex);
    recorder_->sequences.push_back(packet->header().sequence);
    return {};
  }

 private:
  Recorder* recorder_;
  int delay_ms_;
};

fe::Result<fe::OperationRecord> invoke(fe::GraphInstance& instance, std::string_view node,
                                       std::string_view operation) {
  fe::OperationRequest request;
  request.node = std::string(node);
  request.operation = std::string(operation);
  request.caller = "test";
  return instance.invoke_operation(request);
}

std::int64_t result_int(const fe::OperationRecord& record, std::string_view id) {
  const std::int64_t* value = record.result.get<std::int64_t>(id);
  REQUIRE(value != nullptr);
  return *value;
}

void check_increasing(const std::vector<std::uint64_t>& sequences) {
  for (std::size_t i = 1; i < sequences.size(); ++i) {
    CHECK(sequences[i] > sequences[i - 1]);
  }
}

}  // namespace

TEST_CASE("scan.tracking drops a frame whose other half times out, and resets its map") {
  const fe::scanner::Simulator sim = make_sim(1600, 1200);
  const TrackingInputs in = tracking_inputs(sim, 6);
  fe::NodeRegistry registry;
  REQUIRE(fe::scanner::register_all(registry).ok());
  std::vector<fe::Packet> points = in.points;
  points.erase(points.begin() + 2);
  // The points source ends 2 s after its last packet: frame 2's markers wait in the group
  // until the 300 ms timeout, not until the end of input. The timeout is wide so that a
  // descheduled source thread on a loaded machine does not time out a complete frame.
  REQUIRE(registry
              .register_node(PacketSource::describe("test.points", fe::scanner::kPoints3DDataType),
                             [points] { return std::make_unique<PacketSource>(points, 2000); })
              .ok());
  REQUIRE(
      registry
          .register_node(PacketSource::describe("test.markers", fe::scanner::kMarkers3DDataType),
                         [&in] { return std::make_unique<PacketSource>(in.markers, 2000); })
          .ok());
  fe::NodeOptions tracking;
  fe::InputGroupConfig group = fe::InputGroupConfig::exact_key({fe::PacketField::sequence()});
  group.timeout_ns = 300'000'000;
  group.missing = fe::MissingPolicy::DropIncomplete;
  tracking.input_groups["frame"] = group;
  fe::GraphBuilder builder("tracking", registry);
  builder.add_node("points", "test.points")
      .add_node("markers", "test.markers")
      .add_node("tracking", std::string(fe::scanner::kTrackingType), tracking)
      .connect({"points", "out"}, {"tracking", "points3d"})
      .connect({"markers", "out"}, {"tracking", "markers3d"})
      .add_output("posed_frame", {"tracking", "posed_frame"});
  const fe::Result<fe::GraphRevision> graph = builder.build();
  REQUIRE_MESSAGE(graph.ok(), graph.status().to_string());
  fe::Result<std::unique_ptr<fe::Engine>> engine = fe::Engine::create();
  REQUIRE(engine.ok());
  fe::Result<std::unique_ptr<fe::GraphInstance>> instance = (*engine)->instantiate(*graph);
  REQUIRE(instance.ok());
  fe::RunOptions options;
  options.mode = fe::RunMode::FiniteBatch;
  const fe::Result<fe::RunResult> run = (*instance)->run_finite_batch(options);
  REQUIRE(run.ok());
  REQUIRE_MESSAGE(run->status.ok(), run->status.to_string());
  const std::vector<fe::PacketRef>& out = run->outputs.at("posed_frame");
  REQUIRE(out.size() == 5);
  const std::vector<std::uint64_t> expected = {0, 1, 3, 4, 5};
  for (std::size_t i = 0; i < out.size(); ++i) {
    CHECK(out[i]->header().sequence == expected[i]);
  }
  bool found = false;
  for (const fe::InputGroupMetrics& m : (*instance)->input_group_metrics()) {
    if (m.node == "tracking" && m.group == "frame") {
      found = true;
      CHECK(m.complete == 5);
      CHECK(m.incomplete == 1);
      CHECK(m.timeouts == 1);
    }
  }
  CHECK(found);

  // tracking.reset_map between runs: the map of the run that ended is cleared.
  const fe::Result<fe::OperationRecord> reset =
      invoke(**instance, "tracking", fe::scanner::kResetMapOperation);
  REQUIRE_MESSAGE(reset.ok(), reset.status().to_string());
  CHECK(reset->state == fe::OperationState::Succeeded);
  CHECK(result_int(*reset, "markers") > 0);
  CHECK(result_int(*reset, "world_epoch") == 1);
  const fe::Result<fe::OperationRecord> again =
      invoke(**instance, "tracking", fe::scanner::kResetMapOperation);
  REQUIRE(again.ok());
  CHECK(result_int(*again, "markers") == 0);
  CHECK(result_int(*again, "world_epoch") == 2);
}

TEST_CASE("scan.frame_replay counts the frames its ring drops when the consumer is slow") {
  const fe::scanner::Simulator sim = make_sim(64, 48);
  const ScratchDir dir;
  write_frames(sim, dir.path(), 4);
  fe::NodeRegistry registry;
  REQUIRE(fe::scanner::register_all(registry).ok());
  Recorder recorder;
  REQUIRE(registry
              .register_node(SlowSink::describe("test.slow_sink", fe::scanner::kFramesDataType),
                             [&recorder] { return std::make_unique<SlowSink>(&recorder, 10); })
              .ok());
  fe::NodeOptions replay;
  replay.config.set("directory", dir.path());
  replay.config.set("fps", 500.0);
  replay.config.set("loops", std::int64_t{20});
  replay.config.set("ring", std::int64_t{2});
  fe::GraphBuilder builder("replay", registry);
  builder.add_node("replay", std::string(fe::scanner::kFrameReplayType), replay)
      .add_node("sink", "test.slow_sink")
      .connect({"replay", "frames"}, {"sink", "in"},
               fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 1));
  const fe::Result<fe::GraphRevision> graph = builder.build();
  REQUIRE_MESSAGE(graph.ok(), graph.status().to_string());
  fe::Result<std::unique_ptr<fe::Engine>> engine = fe::Engine::create();
  REQUIRE(engine.ok());
  fe::Result<std::unique_ptr<fe::GraphInstance>> instance = (*engine)->instantiate(*graph);
  REQUIRE(instance.ok());
  fe::RunOptions options;
  options.mode = fe::RunMode::FiniteBatch;
  const fe::Result<fe::RunResult> run = (*instance)->run_finite_batch(options);
  REQUIRE(run.ok());
  REQUIRE_MESSAGE(run->status.ok(), run->status.to_string());
  const fe::Result<fe::OperationRecord> stats =
      invoke(**instance, "replay", fe::scanner::kReplayStatsOperation);
  REQUIRE_MESSAGE(stats.ok(), stats.status().to_string());
  const std::int64_t captured = result_int(*stats, "captured");
  const std::int64_t emitted = result_int(*stats, "emitted");
  const std::int64_t dropped = result_int(*stats, "dropped");
  // 80 frames in 160 ms against a sink that takes 10 ms per frame: most are dropped.
  CHECK(captured == 80);
  CHECK(emitted + dropped == captured);
  CHECK(dropped > 20);
  const std::scoped_lock lock(recorder.mutex);
  CHECK(static_cast<std::int64_t>(recorder.sequences.size()) == emitted);
  check_increasing(recorder.sequences);
  // The last captured frame is never dropped (the ring keeps the newest).
  REQUIRE_FALSE(recorder.sequences.empty());
  CHECK(recorder.sequences.back() == 79);
  for (const fe::EdgeMetrics& e : (*instance)->edge_metrics()) {
    CHECK(e.dropped == 0);
  }
}

TEST_CASE("scan.frame_replay rejects a directory without frames") {
  const ScratchDir dir;
  fe::Result<fe::NodeTestHarness> harness =
      fe::NodeTestHarness::of(scanner_registry(), fe::scanner::kFrameReplayType);
  REQUIRE(harness.ok());
  fe::NodeTestCase test;
  test.options.config.set("directory", dir.path());
  const fe::Status status = harness->run(test).status();
  CHECK(status.code() == fe::StatusCode::FailedPrecondition);
  CHECK(status.to_string().find("left_000000.pgm") != std::string::npos);
  fe::NodeTestCase no_directory;
  CHECK(harness->run(no_directory).status().code() == fe::StatusCode::InvalidArgument);
}

TEST_CASE("the Main graph replays frames into posed frames in sequence order") {
  constexpr std::uint64_t kFrames = 6;
  const fe::scanner::Simulator sim = make_sim(640, 480);
  const ScratchDir dir;
  write_frames(sim, dir.path(), kFrames);
  fe::NodeRegistry registry;
  REQUIRE(fe::scanner::register_all(registry).ok());
  fe::scanner::MainGraphOptions options;
  options.source_config.set("directory", dir.path());
  options.source_config.set("fps", 20.0);
  options.source_config.set("loops", std::int64_t{2});
  options.source_config.set("ring", std::int64_t{64});
  options.calibration_path = dir.path() + "/calibration.bin";
  options.workers = 1;
  const fe::Result<fe::GraphRevision> graph = fe::scanner::build_main_graph(registry, options);
  REQUIRE_MESSAGE(graph.ok(), graph.status().to_string());
  fe::Result<std::unique_ptr<fe::Engine>> engine = fe::Engine::create();
  REQUIRE(engine.ok());
  fe::Result<std::unique_ptr<fe::GraphInstance>> instance = (*engine)->instantiate(*graph);
  REQUIRE_MESSAGE(instance.ok(), instance.status().to_string());
  std::vector<std::uint64_t> sequences;
  std::vector<PosedFrame> frames;
  std::vector<std::int64_t> latency_ns;
  fe::scanner::PreviewMirror mirror;
  std::vector<std::uint64_t> preview_frames;
  fe::RunOptions run_options;
  run_options.mode = fe::RunMode::FiniteBatch;
  run_options.on_output = [&](std::string_view output, const fe::PacketRef& packet) {
    if (output == fe::scanner::kPreviewOutput) {
      const fe::scanner::PreviewDelta delta = decode_delta(*packet);
      CHECK(packet->header().sequence == delta.frame);
      preview_frames.push_back(delta.frame);
      CHECK(mirror.apply(delta).ok());
      return;
    }
    REQUIRE(output == fe::scanner::kPosedFrameOutput);
    latency_ns.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now().time_since_epoch())
                             .count() -
                         packet->header().event_time_ns);
    sequences.push_back(packet->header().sequence);
    frames.push_back(decode(*packet));
  };
  const fe::Result<fe::RunResult> run = (*instance)->run_finite_batch(std::move(run_options));
  REQUIRE(run.ok());
  REQUIRE_MESSAGE(run->status.ok(), run->status.to_string());
  const fe::Result<fe::OperationRecord> stats = invoke(
      **instance, std::string(fe::scanner::kMainSourceNode), fe::scanner::kReplayStatsOperation);
  REQUIRE(stats.ok());
  CHECK(result_int(*stats, "dropped") == 0);
  REQUIRE(sequences.size() == 2 * kFrames);
  for (std::size_t i = 0; i < sequences.size(); ++i) {
    CHECK(sequences[i] == i);
    CHECK(frames[i].pose.frame == i);
    CHECK(latency_ns[i] > 0);
  }
  // The first frame defines the world; the replay restarts at sequence kFrames with a jump
  // back to the first pose, where the tracker relocalizes (or loses the frame, never guesses).
  CHECK(frames[0].pose.status == TrackingStatus::Ok);
  std::size_t posed = 0;
  for (const PosedFrame& f : frames) {
    posed += f.pose.status != TrackingStatus::Lost ? 1 : 0;
    CHECK(f.points.points.size() > 0);
  }
  CHECK(posed >= kFrames);
  if (frames[kFrames].pose.status != TrackingStatus::Lost) {
    const fe::scanner::RigidTransform a = frames[0].pose.world_from_camera;
    const fe::scanner::RigidTransform b = frames[kFrames].pose.world_from_camera;
    CHECK(norm(a.translation - b.translation) < 0.5);
  }
  // The preview: in frame order, and its mirror is the producer's state.
  REQUIRE_FALSE(preview_frames.empty());
  check_increasing(preview_frames);
  const fe::Result<fe::OperationRecord> snapshot = invoke(
      **instance, fe::scanner::kMainPreviewFusionNode, fe::scanner::kExportSnapshotOperation);
  REQUIRE_MESSAGE(snapshot.ok(), snapshot.status().to_string());
  CHECK(result_int(*snapshot, "voxels") > 1000);
  CHECK(static_cast<std::size_t>(result_int(*snapshot, "voxels")) == mirror.voxel_count());
  CHECK(static_cast<std::uint64_t>(result_int(*snapshot, "digest")) == mirror.digest());
  CHECK(result_int(*snapshot, "frames_fused") + result_int(*snapshot, "frames_lost") ==
        static_cast<std::int64_t>(2 * kFrames));
}

namespace {

// A posed frame whose points are a flat `n` x `n` patch (0.1 mm apart) at depth 300 in front of
// a camera translated to `at` (identity rotation).
fe::Packet patch_frame(std::uint64_t frame, fe::scanner::Vec3 at, TrackingStatus status,
                       std::uint32_t epoch, int n) {
  PosedFrame f;
  f.pose.frame = frame;
  f.pose.status = status;
  f.pose.world_epoch = epoch;
  f.pose.world_from_camera.translation = at;
  f.points.frame = frame;
  f.markers.frame = frame;
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      f.points.points.push_back({{(i - (n / 2)) * 0.1, (j - (n / 2)) * 0.1, 300.0}, 0, 0.0});
    }
  }
  fe::Packet packet = bytes_packet(frame, fe::scanner::encode_posed_frame(f));
  packet.header().event_time_ns = static_cast<std::int64_t>(frame);
  return packet;
}

// Waits until `flag` is set, for at most 10 s (the waits below hold an engine worker).
void wait_bounded(const std::atomic<bool>& flag) {
  const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!flag.load() && std::chrono::steady_clock::now() < give_up) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

// A source that emits one packet every `period_us` microseconds (as a camera would), then ends.
// With `resume`, it waits after the first packet until `*resume` is set, then paces the rest
// from that moment.
class PacedSource final : public fe::Node {
 public:
  PacedSource(std::vector<fe::Packet> packets, int period_us,
              const std::atomic<bool>* resume = nullptr)
      : packets_(std::move(packets)), period_us_(period_us), resume_(resume) {}

  fe::Status start(fe::LifecycleContext& /*ctx*/) override {
    next_ = 0;
    t0_ = std::chrono::steady_clock::now();
    return {};
  }

  fe::Status process(fe::ProcessContext& ctx) override {
    if (next_ >= packets_.size()) {
      ctx.source_done();
      return {};
    }
    if (next_ == 1 && resume_ != nullptr) {
      wait_bounded(*resume_);
      t0_ = std::chrono::steady_clock::now() - std::chrono::microseconds(period_us_);
    }
    std::this_thread::sleep_until(t0_ + std::chrono::microseconds(period_us_ * next_));
    return ctx.emit(0, packets_[next_++]);
  }

 private:
  std::vector<fe::Packet> packets_;
  long long period_us_;
  const std::atomic<bool>* resume_;
  std::size_t next_ = 0;
  std::chrono::steady_clock::time_point t0_;
};

struct PreviewRun {
  std::size_t deltas = 0;
  std::size_t gaps = 0;
  bool in_order = true;
  bool saw_reset_after_start = false;
  std::uint64_t fusion_dropped = 0;
  std::uint64_t coalesced = 0;
  std::uint64_t merged_away = 0;
  fe::scanner::PreviewMirror mirror;
  std::int64_t snapshot_voxels = 0;
  std::uint64_t snapshot_digest = 0;
  std::int64_t frames_fused = 0;
  std::int64_t frames_lost = 0;
  std::vector<fe::scanner::PreviewVoxel> ply;
};

// Reads write_preview_ply()'s format back.
std::vector<fe::scanner::PreviewVoxel> read_preview_ply(const std::string& path) {
  fe::Result<std::vector<std::uint8_t>> bytes = fe::scanner::read_file(path);
  REQUIRE(bytes.ok());
  const std::string text(bytes->begin(), bytes->end());
  const std::size_t end = text.find("end_header\n");
  REQUIRE(end != std::string::npos);
  const std::size_t count_at = text.find("element vertex ");
  REQUIRE(count_at != std::string::npos);
  const std::size_t count = std::stoul(text.substr(count_at + 15));
  const std::size_t body = end + 11;
  constexpr std::size_t kVertex = 30;
  REQUIRE(bytes->size() == body + (count * kVertex));
  std::vector<fe::scanner::PreviewVoxel> voxels(count);
  for (std::size_t i = 0; i < count; ++i) {
    // Little-endian host.
    std::array<float, 7> f{};
    std::memcpy(f.data(), bytes->data() + body + (i * kVertex), 28);
    std::memcpy(&voxels[i].frames, bytes->data() + body + (i * kVertex) + 28, 2);
    voxels[i].position = {f[0], f[1], f[2]};
    voxels[i].normal = {f[3], f[4], f[5]};
    voxels[i].weight = f[6];
  }
  return voxels;
}

// Runs test.posed (one frame every `period_us`) -> preview_fusion (DropOldest, 1 packet) ->
// "preview" (Coalesce, 1 packet, preview_delta_coalesce(), as in the Main graph) with a consumer
// that sleeps `delay_ms` per delta, then exports the snapshot (to `ply` when not empty).
// With `delay_ms` > 0 the consumer also holds its first delta until a later one was merged into
// the queued delta, and the source sends the frames after the first only once the consumer
// holds it: the output coalesces however slow the fusion is on this machine (an unoptimized
// build on a loaded CI runner takes about 10 ms per frame, longer than a fixed delay, and
// fuses only a few of the frames).
// `largest_pooled` > 0 shrinks the Coalesce function's largest pooled buffer.
void run_preview_graph(const std::vector<fe::Packet>& frames, int period_us, int delay_ms,
                       const std::string& ply, PreviewRun& out, std::size_t largest_pooled = 0) {
  const bool gated = delay_ms > 0;
  std::atomic<bool> stalled{false};  // the consumer holds its first delta
  std::atomic<bool> merged{false};   // a delta was merged into the queued one
  fe::NodeRegistry registry;
  REQUIRE(fe::scanner::register_all(registry).ok());
  REQUIRE(registry
              .register_node(PacketSource::describe("test.posed", fe::scanner::kPosedFrameDataType),
                             [frames, period_us, gated, &stalled] {
                               return std::make_unique<PacedSource>(frames, period_us,
                                                                    gated ? &stalled : nullptr);
                             })
              .ok());
  fe::EdgeOptions coalesce = fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Coalesce, 1);
  fe::Result<fe::CoalesceFunction> merge =
      largest_pooled > 0 ? fe::scanner::detail::preview_delta_coalesce(largest_pooled)
                         : fe::scanner::preview_delta_coalesce();
  REQUIRE(merge.ok());
  coalesce.coalesce = [merge = *merge, &merged](const fe::Packet& queued,
                                                const fe::Packet& incoming) {
    merged.store(true);
    return merge(queued, incoming);
  };
  fe::GraphBuilder builder("preview", registry);
  builder.add_node("posed", "test.posed")
      .add_node("fusion", std::string(fe::scanner::kPreviewFusionType))
      .connect({"posed", "out"}, {"fusion", "posed_frame"},
               fe::EdgeOptions::with_policy(fe::QueueFullPolicy::DropOldest, 1))
      .add_output("preview", {"fusion", "preview_delta"}, coalesce);
  const fe::Result<fe::GraphRevision> graph = builder.build();
  REQUIRE_MESSAGE(graph.ok(), graph.status().to_string());
  fe::Result<std::unique_ptr<fe::Engine>> engine = fe::Engine::create();
  REQUIRE(engine.ok());
  fe::Result<std::unique_ptr<fe::GraphInstance>> instance = (*engine)->instantiate(*graph);
  REQUIRE_MESSAGE(instance.ok(), instance.status().to_string());
  fe::RunOptions options;
  options.mode = fe::RunMode::FiniteBatch;
  std::uint64_t last_frame = 0;
  options.on_output = [&](std::string_view /*output*/, const fe::PacketRef& packet) {
    if (gated && out.deltas == 0) {
      stalled.store(true);
      wait_bounded(merged);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    const fe::scanner::PreviewDelta delta = decode_delta(*packet);
    if (out.deltas > 0 && delta.frame <= last_frame) {
      out.in_order = false;
    }
    out.saw_reset_after_start = out.saw_reset_after_start || (out.deltas > 0 && delta.reset);
    last_frame = delta.frame;
    out.merged_away += delta.last_delta - delta.first_delta;
    ++out.deltas;
    out.gaps += out.mirror.apply(delta).ok() ? 0 : 1;
  };
  const fe::Result<fe::RunResult> run = (*instance)->run_finite_batch(std::move(options));
  REQUIRE(run.ok());
  REQUIRE_MESSAGE(run->status.ok(), run->status.to_string());
  for (const fe::EdgeMetrics& e : (*instance)->edge_metrics()) {
    if (e.policy == fe::QueueFullPolicy::DropOldest) {
      out.fusion_dropped += e.dropped;
    } else if (e.policy == fe::QueueFullPolicy::Coalesce) {
      out.coalesced += e.coalesced;
      CHECK(e.dropped == 0);
    }
  }
  fe::OperationRequest request;
  request.node = "fusion";
  request.operation = std::string(fe::scanner::kExportSnapshotOperation);
  request.caller = "test";
  request.args.set("path", ply);
  const fe::Result<fe::OperationRecord> snapshot = (*instance)->invoke_operation(request);
  REQUIRE_MESSAGE(snapshot.ok(), snapshot.status().to_string());
  REQUIRE(snapshot->state == fe::OperationState::Succeeded);
  out.snapshot_voxels = result_int(*snapshot, "voxels");
  out.snapshot_digest = static_cast<std::uint64_t>(result_int(*snapshot, "digest"));
  out.frames_fused = result_int(*snapshot, "frames_fused");
  out.frames_lost = result_int(*snapshot, "frames_lost");
  if (!ply.empty()) {
    out.ply = read_preview_ply(ply);
  }
}

bool voxel_less(const fe::scanner::PreviewVoxel& a, const fe::scanner::PreviewVoxel& b) {
  return std::tie(a.position[0], a.position[1], a.position[2]) <
         std::tie(b.position[0], b.position[1], b.position[2]);
}

}  // namespace

TEST_CASE("a slow preview consumer rebuilds the producer's state from coalesced deltas") {
  // 160 frames of a 16 mm patch moving 2 mm per frame (sweeping back and forth so blocks are
  // revisited), every 9th frame lost and placed far away; from frame 100 a new world epoch
  // in another region. A frame every 0.3 ms is faster than the fusion (about 0.6 ms for these
  // 25600 points on an M1): its DropOldest input drops frames; the 4 ms consumer makes the
  // output coalesce.
  std::vector<fe::Packet> frames;
  for (std::uint64_t f = 0; f < 160; ++f) {
    const bool lost = f % 9 == 4;
    const std::uint32_t epoch = f < 100 ? 0 : 1;
    const double sweep = static_cast<double>(f % 40 < 20 ? f % 40 : 40 - (f % 40)) * 2.0;
    const fe::scanner::Vec3 at =
        lost ? fe::scanner::Vec3{500, 0, 0} : fe::scanner::Vec3{sweep, epoch == 0 ? 0.0 : 200.0, 0};
    frames.push_back(
        patch_frame(f, at, lost ? TrackingStatus::Lost : TrackingStatus::Ok, epoch, 160));
  }
  const ScratchDir dir;
  PreviewRun run;
  run_preview_graph(frames, 300, 4, dir.path() + "/preview.ply", run);
  MESSAGE("deltas " << run.deltas << ", fusion input dropped " << run.fusion_dropped
                    << ", coalesced " << run.coalesced << ", deltas merged away " << run.merged_away
                    << ", fused " << run.frames_fused << ", lost " << run.frames_lost);
  CHECK(run.fusion_dropped > 0);
  CHECK(run.coalesced > 0);
  CHECK(run.merged_away == run.coalesced);
  CHECK(run.gaps == 0);
  CHECK(run.in_order);
  // Exactly the producer's state.
  CHECK(run.snapshot_voxels > 0);
  CHECK(static_cast<std::size_t>(run.snapshot_voxels) == run.mirror.voxel_count());
  CHECK(run.snapshot_digest == run.mirror.digest());
  std::vector<fe::scanner::PreviewVoxel> mirrored;
  for (const auto& [key, block] : run.mirror.blocks()) {
    mirrored.insert(mirrored.end(), block.voxels.begin(), block.voxels.end());
  }
  REQUIRE(mirrored.size() == run.ply.size());
  std::sort(mirrored.begin(), mirrored.end(), voxel_less);
  std::sort(run.ply.begin(), run.ply.end(), voxel_less);
  for (std::size_t i = 0; i < mirrored.size(); ++i) {
    run.ply[i].index = mirrored[i].index;  // the PLY has no voxel index
    REQUIRE(run.ply[i] == mirrored[i]);
  }
  // The epoch change cleared the state (only the epoch-1 region is left) and no lost frame
  // was fused.
  for (const fe::scanner::PreviewVoxel& v : mirrored) {
    REQUIRE(v.position[1] > 150);
    REQUIRE(v.position[0] < 400);
  }
}

TEST_CASE("a merged preview delta larger than the pooled buffers does not fail the run") {
  // Regression: a merge beyond the coalesce pool's largest size class (256 MiB in the Main
  // graph, after a long consumer stall) failed the run. Here the largest pooled buffer is
  // 16 KiB and a single delta of this patch is already larger.
  std::vector<fe::Packet> frames;
  for (std::uint64_t f = 0; f < 60; ++f) {
    const double sweep = static_cast<double>(f % 20) * 2.0;
    frames.push_back(patch_frame(f, fe::scanner::Vec3{sweep, 0, 0}, TrackingStatus::Ok, 0, 160));
  }
  PreviewRun run;
  run_preview_graph(frames, 300, 4, "", run, std::size_t{16} << 10U);
  MESSAGE("deltas " << run.deltas << ", coalesced " << run.coalesced << ", fused "
                    << run.frames_fused);
  CHECK(run.coalesced > 0);
  CHECK(run.gaps == 0);
  CHECK(run.snapshot_digest == run.mirror.digest());
}

TEST_CASE("preview deltas reach a prompt consumer in frame order") {
  std::vector<fe::Packet> frames;
  for (std::uint64_t f = 0; f < 60; ++f) {
    const bool lost = f % 10 == 3;
    const std::uint32_t epoch = f < 30 ? 0 : 1;
    const fe::scanner::Vec3 at{lost ? 500.0 : static_cast<double>(f), epoch == 0 ? 0.0 : 200.0, 0};
    frames.push_back(
        patch_frame(f, at, lost ? TrackingStatus::Lost : TrackingStatus::Ok, epoch, 20));
  }
  // The fusion may fall behind the source on a loaded machine: drops are allowed, but every
  // frame is fused, lost, or counted as dropped on the input edge.
  PreviewRun run;
  run_preview_graph(frames, 2000, 0, "", run);
  CHECK(run.gaps == 0);
  CHECK(run.in_order);
  CHECK(run.saw_reset_after_start);
  CHECK(run.frames_fused + run.frames_lost + static_cast<std::int64_t>(run.fusion_dropped) == 60);
  CHECK(run.mirror.digest() == run.snapshot_digest);
  for (const auto& [key, block] : run.mirror.blocks()) {
    for (const fe::scanner::PreviewVoxel& v : block.voxels) {
      CHECK(v.position[1] > 150);
      CHECK(v.position[0] < 400);
    }
  }
}

TEST_CASE("Main graph instances in one process run, cancel and stop independently") {
  // Two graphs built separately (a recognition pool each) and a second instance of the first
  // graph, which shares that graph's pool. Cancelling and destroying the second instance in
  // the middle of its run must leave the first one's workers running.
  constexpr std::uint64_t kFrames = 6;
  const fe::scanner::Simulator sim = make_sim(640, 480);
  const ScratchDir dir;
  write_frames(sim, dir.path(), kFrames);
  fe::NodeRegistry registry;
  REQUIRE(fe::scanner::register_all(registry).ok());
  fe::scanner::MainGraphOptions options;
  options.source_config.set("directory", dir.path());
  options.source_config.set("fps", 20.0);
  options.source_config.set("loops", std::int64_t{2});
  options.source_config.set("ring", std::int64_t{64});
  options.calibration_path = dir.path() + "/calibration.bin";
  options.workers = 2;
  const fe::Result<fe::GraphRevision> graph_a = fe::scanner::build_main_graph(registry, options);
  const fe::Result<fe::GraphRevision> graph_b = fe::scanner::build_main_graph(registry, options);
  REQUIRE(graph_a.ok());
  REQUIRE(graph_b.ok());
  fe::Result<std::unique_ptr<fe::Engine>> engine = fe::Engine::create();
  REQUIRE(engine.ok());
  fe::Result<std::unique_ptr<fe::GraphInstance>> a = (*engine)->instantiate(*graph_a);
  fe::Result<std::unique_ptr<fe::GraphInstance>> twin = (*engine)->instantiate(*graph_a);
  fe::Result<std::unique_ptr<fe::GraphInstance>> b = (*engine)->instantiate(*graph_b);
  REQUIRE(a.ok());
  REQUIRE(twin.ok());
  REQUIRE(b.ok());

  struct Outcome {
    std::mutex mutex;
    std::vector<std::vector<std::uint8_t>> posed;
    std::atomic<bool> first{false};
    fe::Status status;
  };
  const auto run = [](fe::GraphInstance& instance, Outcome& out) {
    fe::RunOptions run_options;
    run_options.mode = fe::RunMode::FiniteBatch;
    run_options.on_output = [&out](std::string_view output, const fe::PacketRef& packet) {
      if (output != fe::scanner::kPosedFrameOutput) {
        return;
      }
      const auto* data = reinterpret_cast<const std::uint8_t*>(packet->payload(0).data());
      const std::scoped_lock lock(out.mutex);
      out.posed.emplace_back(data, data + packet->payload(0).length());
      out.first.store(true);
    };
    const fe::Result<fe::RunResult> result = instance.run_finite_batch(std::move(run_options));
    out.status = result.ok() ? result->status : result.status();
  };
  Outcome out_a;
  Outcome out_twin;
  Outcome out_b;
  std::thread thread_a([&] { run(**a, out_a); });
  std::thread thread_b([&] { run(**b, out_b); });
  std::thread thread_twin([&] { run(**twin, out_twin); });
  while (!out_twin.first.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  (*twin)->cancel();
  thread_twin.join();
  CHECK(out_twin.status.code() == fe::StatusCode::Cancelled);
  twin->reset();  // stops and joins the twin's workers while `a` is still running
  thread_a.join();
  thread_b.join();
  REQUIRE_MESSAGE(out_a.status.ok(), out_a.status.to_string());
  REQUIRE_MESSAGE(out_b.status.ok(), out_b.status.to_string());
  CHECK(out_twin.posed.size() < 2 * kFrames);
  REQUIRE(out_a.posed.size() == 2 * kFrames);
  // Recognition does not depend on the scheduling: both graphs give the same posed frames.
  CHECK(out_a.posed == out_b.posed);
  for (std::size_t i = 0; i < out_twin.posed.size(); ++i) {
    CHECK(out_twin.posed[i] == out_a.posed[i]);
  }
}
