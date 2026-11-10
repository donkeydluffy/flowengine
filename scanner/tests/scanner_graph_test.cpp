// scan.tracking and scan.frame_replay as nodes, and the Main graph (main_graph.h): frame
// order, the source's drop counter, the tracking group's timeout and tracking.reset_map.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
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
  fe::RunOptions run_options;
  run_options.mode = fe::RunMode::FiniteBatch;
  run_options.on_output = [&](std::string_view /*output*/, const fe::PacketRef& packet) {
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
}
