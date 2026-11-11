// scan.laser_extract, scan.marker_detect, scan.laser_recon and scan.marker_recon through the
// Node Test Harness, in a graph after scan.sim_source, and with a calibration artifact bound
// by a Run Plan.
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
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
#include "flowengine/packet.h"
#include "flowengine/phase_context.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "flowengine_scanner/camera.h"
#include "flowengine_scanner/ground_truth.h"
#include "flowengine_scanner/markers.h"
#include "flowengine_scanner/nodes.h"
#include "flowengine_scanner/payloads.h"
#include "flowengine_scanner/recon.h"
#include "flowengine_scanner/simulator.h"
#include "flowengine_scanner/stripes.h"

namespace {

using fe::scanner::Markers2D;
using fe::scanner::Markers3D;
using fe::scanner::Points3D;
using fe::scanner::StereoCalibration;
using fe::scanner::Stripes2D;

constexpr std::int64_t kWidth = 640;
constexpr std::int64_t kHeight = 480;
constexpr std::int64_t kFrames = 4;

fe::ParamSet sim_config() {
  fe::ParamSet config;
  config.set("width", kWidth);
  config.set("height", kHeight);
  config.set("frames", kFrames);
  config.set("scene", std::string("test_part"));
  return config;
}

fe::scanner::Simulator make_sim() {
  const fe::Result<fe::scanner::SimulatorConfig> config =
      fe::scanner::sim_source_config(sim_config());
  REQUIRE(config.ok());
  fe::Result<fe::scanner::Simulator> sim = fe::scanner::Simulator::create(*config);
  REQUIRE(sim.ok());
  return std::move(sim).value();
}

// A unique directory under the system temporary directory, removed on destruction.
class ScratchDir {
 public:
  ScratchDir() {
    static std::atomic<int> counter{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    std::error_code error;
    do {
      path_ = std::filesystem::temp_directory_path() / ("fe-scan-test-" + std::to_string(stamp) +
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

  std::string file(const std::string& name) const { return (path_ / name).string(); }
  std::string path() const { return path_.string(); }

 private:
  std::filesystem::path path_;
};

std::string write_calibration(const ScratchDir& dir, const std::string& name,
                              const StereoCalibration& calibration) {
  const std::string path = dir.file(name);
  REQUIRE(fe::scanner::write_file(path, fe::scanner::encode_calibration(calibration)).ok());
  return path;
}

fe::NodeRegistry& scanner_registry() {
  static fe::NodeRegistry registry;
  static const bool registered = fe::scanner::register_all(registry).ok();
  REQUIRE(registered);
  return registry;
}

fe::Result<fe::NodeTestResult> run_node(std::string_view type, fe::NodeTestCase test) {
  fe::Result<fe::NodeTestHarness> harness = fe::NodeTestHarness::of(scanner_registry(), type);
  REQUIRE(harness.ok());
  return harness->run(test);
}

std::vector<fe::Packet> packets_of(const std::vector<fe::PacketRef>& refs) {
  std::vector<fe::Packet> packets;
  packets.reserve(refs.size());
  for (const fe::PacketRef& ref : refs) {
    packets.push_back(*ref);
  }
  return packets;
}

// The frames packets of scan.sim_source with sim_config().
std::vector<fe::Packet> sim_frames() {
  fe::NodeTestCase test;
  test.options.config = sim_config();
  const fe::Result<fe::NodeTestResult> result = run_node(fe::scanner::kSimSourceType, test);
  REQUIRE_MESSAGE(result.ok(), result.status().to_string());
  return packets_of(result->output("frames"));
}

std::vector<std::uint8_t> payload_bytes(const fe::Packet& packet) {
  REQUIRE(packet.payload_count() == 1);
  const auto* data = reinterpret_cast<const std::uint8_t*>(packet.payload(0).data());
  return {data, data + packet.payload(0).length()};
}

// Runs a recognition node over the frames and returns its packets.
std::vector<fe::Packet> recognize(std::string_view type, const std::vector<fe::Packet>& frames,
                                  const fe::ParamSet& config) {
  fe::NodeTestCase test;
  test.options.config = config;
  test.inputs["frames"] = frames;
  const fe::Result<fe::NodeTestResult> result = run_node(type, test);
  REQUIRE_MESSAGE(result.ok(), result.status().to_string());
  return packets_of(result->outputs.begin()->second);
}

fe::ParamSet camera_config(const std::string& camera, std::int64_t workers) {
  fe::ParamSet config;
  config.set("camera", camera);
  config.set("workers", workers);
  return config;
}

fe::ParamSet workers_config(std::int64_t workers) {
  fe::ParamSet config;
  config.set("workers", workers);
  return config;
}

fe::ParamSet path_config(const std::string& path) {
  fe::ParamSet config;
  config.set("calibration_path", path);
  return config;
}

void check_headers(const std::vector<fe::Packet>& out, const std::vector<fe::Packet>& in) {
  REQUIRE(out.size() == in.size());
  for (std::size_t i = 0; i < out.size(); ++i) {
    CHECK(out[i].header().sequence == in[i].header().sequence);
    CHECK(out[i].header().event_time_ns == in[i].header().event_time_ns);
    CHECK(out[i].header().stream_key == in[i].header().stream_key);
  }
}

}  // namespace

TEST_CASE("scan.laser_extract and scan.marker_detect equal the direct functions") {
  const fe::scanner::Simulator sim = make_sim();
  const std::vector<fe::Packet> frames = sim_frames();
  REQUIRE(frames.size() == kFrames);
  // The three nodes run at the same time: 0 and 3 workers with a pool per node, then 2 workers
  // each in one shared pool.
  struct Setup {
    std::int64_t workers;
    std::string pool;
  };
  for (const Setup& setup : {Setup{0, ""}, Setup{3, ""}, Setup{2, "nodes_test"}}) {
    CAPTURE(setup.workers);
    CAPTURE(setup.pool);
    fe::ParamSet left_config = camera_config("left", setup.workers);
    fe::ParamSet right_config = camera_config("right", setup.workers);
    fe::ParamSet markers_config = workers_config(setup.workers);
    for (fe::ParamSet* config : {&left_config, &right_config, &markers_config}) {
      config->set("pool", setup.pool);
    }
    std::vector<fe::Packet> left;
    std::vector<fe::Packet> right;
    std::vector<fe::Packet> markers;
    std::thread left_thread(
        [&] { left = recognize(fe::scanner::kLaserExtractType, frames, left_config); });
    std::thread right_thread(
        [&] { right = recognize(fe::scanner::kLaserExtractType, frames, right_config); });
    markers = recognize(fe::scanner::kMarkerDetectType, frames, markers_config);
    left_thread.join();
    right_thread.join();
    check_headers(left, frames);
    check_headers(right, frames);
    check_headers(markers, frames);
    for (std::size_t i = 0; i < frames.size(); ++i) {
      fe::scanner::StereoFrame frame;
      REQUIRE(sim.render(i, frame).ok());
      Stripes2D expected;
      expected.frame = i;
      expected.camera = fe::scanner::kLeftCamera;
      REQUIRE(fe::scanner::extract_stripes(frame.left.view(), {}, expected).ok());
      CHECK(payload_bytes(left[i]) == fe::scanner::encode_stripes2d(expected));
      CHECK_FALSE(expected.points.empty());
      expected.camera = fe::scanner::kRightCamera;
      REQUIRE(fe::scanner::extract_stripes(frame.right.view(), {}, expected).ok());
      CHECK(payload_bytes(right[i]) == fe::scanner::encode_stripes2d(expected));
      Markers2D m;
      m.frame = i;
      m.width = static_cast<std::int32_t>(kWidth);
      m.height = static_cast<std::int32_t>(kHeight);
      REQUIRE(fe::scanner::detect_markers(frame.left.view(), {}, m.left).ok());
      REQUIRE(fe::scanner::detect_markers(frame.right.view(), {}, m.right).ok());
      CHECK(payload_bytes(markers[i]) == fe::scanner::encode_markers2d(m));
    }
  }
}

TEST_CASE("scan.laser_recon and scan.marker_recon equal the direct functions") {
  const fe::scanner::Simulator sim = make_sim();
  const ScratchDir dir;
  const std::string calibration = write_calibration(dir, "calibration.bin", sim.calibration());
  const std::vector<fe::Packet> frames = sim_frames();
  const std::vector<fe::Packet> left =
      recognize(fe::scanner::kLaserExtractType, frames, camera_config("left", 0));
  const std::vector<fe::Packet> right =
      recognize(fe::scanner::kLaserExtractType, frames, camera_config("right", 0));
  const std::vector<fe::Packet> markers =
      recognize(fe::scanner::kMarkerDetectType, frames, workers_config(0));

  fe::NodeTestCase laser;
  laser.options.config = path_config(calibration);
  laser.inputs["stripes_left"] = left;
  laser.inputs["stripes_right"] = right;
  laser.inputs["markers"] = markers;
  const fe::Result<fe::NodeTestResult> points = run_node(fe::scanner::kLaserReconType, laser);
  REQUIRE_MESSAGE(points.ok(), points.status().to_string());
  const std::vector<fe::Packet> points3d = packets_of(points->output("points3d"));
  check_headers(points3d, frames);

  fe::NodeTestCase marker;
  marker.options.config = path_config(calibration);
  marker.inputs["markers"] = markers;
  const fe::Result<fe::NodeTestResult> centers = run_node(fe::scanner::kMarkerReconType, marker);
  REQUIRE_MESSAGE(centers.ok(), centers.status().to_string());
  const std::vector<fe::Packet> markers3d = packets_of(centers->output("markers3d"));
  check_headers(markers3d, frames);

  std::size_t total_points = 0;
  std::size_t total_markers = 0;
  for (std::size_t i = 0; i < frames.size(); ++i) {
    const std::vector<std::uint8_t> l = payload_bytes(left[i]);
    const std::vector<std::uint8_t> r = payload_bytes(right[i]);
    const std::vector<std::uint8_t> m = payload_bytes(markers[i]);
    const fe::Result<Stripes2D> ls = fe::scanner::decode_stripes2d(l.data(), l.size());
    const fe::Result<Stripes2D> rs = fe::scanner::decode_stripes2d(r.data(), r.size());
    const fe::Result<Markers2D> ms = fe::scanner::decode_markers2d(m.data(), m.size());
    REQUIRE((ls.ok() && rs.ok() && ms.ok()));
    Points3D expected_points;
    REQUIRE(
        fe::scanner::reconstruct_laser(sim.calibration(), *ls, *rs, *ms, {}, expected_points).ok());
    CHECK(payload_bytes(points3d[i]) == fe::scanner::encode_points3d(expected_points));
    Markers3D expected_markers;
    REQUIRE(fe::scanner::reconstruct_markers(sim.calibration(), *ms, {}, expected_markers).ok());
    CHECK(payload_bytes(markers3d[i]) == fe::scanner::encode_markers3d(expected_markers));
    total_points += expected_points.points.size();
    total_markers += expected_markers.markers.size();
  }
  CHECK(total_points > 0);
  CHECK(total_markers > 0);

  SUBCASE("a frame missing an input of the group is dropped") {
    fe::NodeTestCase partial = laser;
    std::vector<fe::Packet> some_right = right;
    some_right.erase(some_right.begin() + 1);
    partial.inputs["stripes_right"] = some_right;
    const fe::Result<fe::NodeTestResult> result = run_node(fe::scanner::kLaserReconType, partial);
    REQUIRE_MESSAGE(result.ok(), result.status().to_string());
    const std::vector<fe::PacketRef>& out = result->output("points3d");
    REQUIRE(out.size() == frames.size() - 1);
    std::vector<std::vector<std::uint8_t>> expected;
    for (std::size_t i = 0; i < frames.size(); ++i) {
      if (i != 1) {
        expected.push_back(payload_bytes(points3d[i]));
      }
    }
    for (std::size_t i = 0; i < out.size(); ++i) {
      CHECK(out[i]->header().sequence == (i == 0 ? 0U : i + 1));
      CHECK(payload_bytes(*out[i]) == expected[i]);
    }
  }
}

TEST_CASE("reconstruct_laser tolerates non-finite and far-out right stripe points") {
  const fe::scanner::Simulator sim = make_sim();
  fe::scanner::StereoFrame frame;
  REQUIRE(sim.render(0, frame).ok());
  Stripes2D left;
  left.camera = fe::scanner::kLeftCamera;
  REQUIRE(fe::scanner::extract_stripes(frame.left.view(), {}, left).ok());
  REQUIRE_FALSE(left.points.empty());
  Stripes2D right = left;
  right.camera = fe::scanner::kRightCamera;
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double big = 1e300;
  const std::vector<fe::scanner::Vec2> bad = {{nan, 10.0}, {10.0, nan}, {big, -big}, {-big, big}};
  for (std::size_t i = 0; i < right.points.size(); ++i) {
    right.points[i].center = bad[i % bad.size()];
  }
  const Markers2D no_markers;
  Points3D points;
  REQUIRE(
      fe::scanner::reconstruct_laser(sim.calibration(), left, right, no_markers, {}, points).ok());
  CHECK(points.points.empty());
  // No vote at all with min_votes = 0 and min_vote_fraction = 0: the segment is unmatched.
  fe::scanner::LaserReconOptions lenient;
  lenient.min_votes = 0;
  lenient.min_vote_fraction = 0;
  fe::scanner::LaserReconStats stats;
  REQUIRE(fe::scanner::reconstruct_laser(sim.calibration(), left, right, no_markers, lenient,
                                         points, &stats)
              .ok());
  CHECK(points.points.empty());
  CHECK(stats.unmatched_segments == stats.segments);
}

TEST_CASE("scan.laser_extract rejects an image payload shorter than its metadata") {
  fe::BufferPoolOptions options;
  options.name = "short";
  options.size_classes.push_back({64, 2, 0});
  fe::Result<fe::BufferPool> pool = fe::BufferPool::create(std::move(options));
  REQUIRE(pool.ok());
  fe::Packet packet;
  REQUIRE(packet.metadata().set_int(fe::scanner::kWidthKey, 64).ok());
  REQUIRE(packet.metadata().set_int(fe::scanner::kHeightKey, 65536).ok());
  // Stride x (height - 1) = 262144 x 65535 exceeds 32 bits; the payload is 64 bytes.
  REQUIRE(packet.metadata().set_int(fe::scanner::kStrideKey, 262144).ok());
  for (int k = 0; k < 2; ++k) {
    fe::Result<fe::WritableLease> lease = pool->acquire(64);
    REQUIRE(lease.ok());
    REQUIRE(packet.add_payload(fe::BufferView(std::move(lease).value().publish())).ok());
  }
  fe::NodeTestCase test;
  test.options.config = camera_config("left", 0);
  test.inputs["frames"] = {packet};
  const fe::Result<fe::NodeTestResult> result = run_node(fe::scanner::kLaserExtractType, test);
  REQUIRE_FALSE(result.ok());
  CHECK(result.status().to_string().find("shorter") != std::string::npos);
}

TEST_CASE("the reconstruction nodes reject a missing or invalid calibration in prepare()") {
  const fe::scanner::Simulator sim = make_sim();
  const ScratchDir dir;
  auto prepare_status = [](std::string_view type, const fe::ParamSet& config) {
    fe::NodeTestCase test;
    test.options.config = config;
    return run_node(type, test).status();
  };
  for (const std::string_view type :
       {fe::scanner::kLaserReconType, fe::scanner::kMarkerReconType}) {
    CAPTURE(type);
    // Neither an artifact nor a path.
    const fe::Status none = prepare_status(type, {});
    CHECK(none.code() == fe::StatusCode::FailedPrecondition);
    CHECK(none.to_string().find("calibration_path") != std::string::npos);
    // A path that does not exist.
    const fe::Status missing = prepare_status(type, path_config(dir.file("missing.bin")));
    CHECK_FALSE(missing.ok());
    CHECK(missing.to_string().find("missing.bin") != std::string::npos);
    // Bytes that are not a calibration.
    const std::string garbage = dir.file("garbage.bin");
    REQUIRE(fe::scanner::write_file(garbage, {1, 2, 3, 4, 5, 6, 7, 8}).ok());
    const fe::Status undecodable = prepare_status(type, path_config(garbage));
    CHECK_FALSE(undecodable.ok());
    CHECK(undecodable.to_string().find("garbage.bin") != std::string::npos);
    // Values validate_calibration() rejects.
    StereoCalibration zero_focal = sim.calibration();
    zero_focal.left.fx = 0;
    const fe::Status focal =
        prepare_status(type, path_config(write_calibration(dir, "focal.bin", zero_focal)));
    CHECK(focal.code() == fe::StatusCode::InvalidArgument);
    CHECK(focal.to_string().find("focal.bin") != std::string::npos);
    StereoCalibration long_normal = sim.calibration();
    long_normal.laser_planes[0].normal.x += 0.01;
    CHECK(prepare_status(type, path_config(write_calibration(dir, "normal.bin", long_normal)))
              .code() == fe::StatusCode::InvalidArgument);
  }
  // scan.laser_recon needs a laser plane; scan.marker_recon does not.
  StereoCalibration no_planes = sim.calibration();
  no_planes.laser_planes.clear();
  const fe::ParamSet config = path_config(write_calibration(dir, "planes.bin", no_planes));
  CHECK(prepare_status(fe::scanner::kLaserReconType, config).code() ==
        fe::StatusCode::InvalidArgument);
  CHECK(prepare_status(fe::scanner::kMarkerReconType, config).ok());
}

namespace {

// Records the sequence numbers of the packets it receives on input "in".
struct Recorder {
  std::mutex mutex;
  std::vector<std::uint64_t> sequences;
  std::size_t items = 0;
};

class PayloadSink final : public fe::Node {
 public:
  PayloadSink(Recorder* recorder, bool points) : recorder_(recorder), points_(points) {}

  static fe::NodeDescriptor describe(const std::string& type_id, std::string_view data_type) {
    fe::NodeDescriptor d;
    d.type_id = type_id;
    d.version = {1, 0, 0};
    d.inputs.push_back(fe::PortDescriptor::of("in", std::string(data_type)));
    return d;
  }

  fe::Status process(fe::ProcessContext& ctx) override {
    const fe::Packet* packet = ctx.input(0);
    if (packet == nullptr) {
      return {};
    }
    const fe::BufferView& view = packet->payload(0);
    const auto* data = reinterpret_cast<const std::uint8_t*>(view.data());
    std::size_t items = 0;
    if (points_) {
      FE_ASSIGN_OR_RETURN(const Points3D p, fe::scanner::decode_points3d(data, view.length()));
      items = p.points.size();
    } else {
      FE_ASSIGN_OR_RETURN(const Markers3D m, fe::scanner::decode_markers3d(data, view.length()));
      items = m.markers.size();
    }
    const std::scoped_lock lock(recorder_->mutex);
    recorder_->sequences.push_back(packet->header().sequence);
    recorder_->items += items;
    return {};
  }

 private:
  Recorder* recorder_;
  bool points_;
};

void register_sink(fe::NodeRegistry& registry, const std::string& type_id, Recorder* recorder,
                   bool points) {
  const std::string_view data_type =
      points ? fe::scanner::kPoints3DDataType : fe::scanner::kMarkers3DDataType;
  REQUIRE(registry
              .register_node(
                  PayloadSink::describe(type_id, data_type),
                  [recorder, points] { return std::make_unique<PayloadSink>(recorder, points); })
              .ok());
}

void check_in_order(const Recorder& recorder) {
  REQUIRE(recorder.sequences.size() == kFrames);
  for (std::size_t i = 0; i < recorder.sequences.size(); ++i) {
    CHECK(recorder.sequences[i] == i);
  }
  CHECK(recorder.items > 0);
}

// Publishes the simulator's calibration as memory artifact "calibration" (a Prepare step).
class PublishCalibration final : public fe::Node {
 public:
  explicit PublishCalibration(std::vector<std::uint8_t> bytes) : bytes_(std::move(bytes)) {}

  static fe::NodeDescriptor descriptor() {
    fe::NodeDescriptor d;
    d.type_id = "test.publish_calibration";
    d.version = {1, 0, 0};
    return d;
  }

  fe::Status prepare(fe::LifecycleContext& /*ctx*/) override {
    fe::BufferPoolOptions options;
    options.name = "calibration";
    options.size_classes.push_back({bytes_.size(), 1, 0});
    FE_ASSIGN_OR_RETURN(pool_, fe::BufferPool::create(std::move(options)));
    return {};
  }

  fe::Status process(fe::ProcessContext& ctx) override {
    FE_ASSIGN_OR_RETURN(fe::WritableLease lease, pool_.acquire(bytes_.size()));
    std::memcpy(lease.data(), bytes_.data(), bytes_.size());
    const fe::Status status =
        ctx.phase().publish_artifact("calibration", fe::BufferView(std::move(lease).publish()));
    ctx.source_done();
    return status;
  }

 private:
  std::vector<std::uint8_t> bytes_;
  fe::BufferPool pool_;
};

}  // namespace

TEST_CASE("sim_source -> extract x2 + detect -> laser_recon + marker_recon in a graph") {
  const fe::scanner::Simulator sim = make_sim();
  const ScratchDir dir;
  const std::string calibration = write_calibration(dir, "calibration.bin", sim.calibration());
  fe::NodeRegistry registry;
  REQUIRE(fe::scanner::register_all(registry).ok());
  Recorder points;
  Recorder centers;
  register_sink(registry, "test.points_sink", &points, true);
  register_sink(registry, "test.markers_sink", &centers, false);

  fe::NodeOptions source;
  source.config = sim_config();
  fe::NodeOptions left;
  left.config = camera_config("left", 2);
  fe::NodeOptions right;
  right.config = camera_config("right", 2);
  fe::NodeOptions detect;
  detect.config = workers_config(2);
  fe::NodeOptions recon;
  recon.config = path_config(calibration);
  const fe::EdgeOptions block = fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 4);
  fe::GraphBuilder builder("scan", registry);
  builder.add_node("sim", std::string(fe::scanner::kSimSourceType), source)
      .add_node("extract_left", std::string(fe::scanner::kLaserExtractType), left)
      .add_node("extract_right", std::string(fe::scanner::kLaserExtractType), right)
      .add_node("detect", std::string(fe::scanner::kMarkerDetectType), detect)
      .add_node("laser", std::string(fe::scanner::kLaserReconType), recon)
      .add_node("markers", std::string(fe::scanner::kMarkerReconType), recon)
      .add_node("points_sink", "test.points_sink")
      .add_node("markers_sink", "test.markers_sink")
      .connect({"sim", "frames"}, {"extract_left", "frames"}, block)
      .connect({"sim", "frames"}, {"extract_right", "frames"}, block)
      .connect({"sim", "frames"}, {"detect", "frames"}, block)
      .connect({"extract_left", "stripes2d"}, {"laser", "stripes_left"}, block)
      .connect({"extract_right", "stripes2d"}, {"laser", "stripes_right"}, block)
      .connect({"detect", "markers2d"}, {"laser", "markers"}, block)
      .connect({"detect", "markers2d"}, {"markers", "markers"}, block)
      .connect({"laser", "points3d"}, {"points_sink", "in"}, block)
      .connect({"markers", "markers3d"}, {"markers_sink", "in"}, block);
  const fe::Result<fe::GraphRevision> graph = builder.build();
  REQUIRE_MESSAGE(graph.ok(), graph.status().to_string());
  fe::Result<std::unique_ptr<fe::Engine>> engine = fe::Engine::create();
  REQUIRE(engine.ok());
  fe::Result<std::unique_ptr<fe::GraphInstance>> instance = (*engine)->instantiate(*graph);
  REQUIRE_MESSAGE(instance.ok(), instance.status().to_string());
  fe::RunOptions options;
  options.mode = fe::RunMode::FiniteBatch;
  const fe::Result<fe::RunResult> run = (*instance)->run_finite_batch(std::move(options));
  REQUIRE(run.ok());
  REQUIRE_MESSAGE(run->status.ok(), run->status.to_string());
  {
    const std::scoped_lock lock(points.mutex, centers.mutex);
    check_in_order(points);
    check_in_order(centers);
  }
  bool found_group = false;
  for (const fe::InputGroupMetrics& m : (*instance)->input_group_metrics()) {
    if (m.node == "laser" && m.group == "frame") {
      found_group = true;
      CHECK(m.complete == kFrames);
      CHECK(m.incomplete == 0);
    }
  }
  CHECK(found_group);
}

TEST_CASE("a calibration artifact bound by the Run Plan takes precedence over calibration_path") {
  const fe::scanner::Simulator sim = make_sim();
  const ScratchDir dir;
  fe::NodeRegistry registry;
  REQUIRE(fe::scanner::register_all(registry).ok());
  const std::vector<std::uint8_t> bytes = fe::scanner::encode_calibration(sim.calibration());
  REQUIRE(registry
              .register_node(PublishCalibration::descriptor(),
                             [&bytes] { return std::make_unique<PublishCalibration>(bytes); })
              .ok());
  Recorder centers;
  register_sink(registry, "test.markers_sink", &centers, false);

  fe::GraphBuilder prepare_graph("prepare", registry);
  prepare_graph.add_node("publish", "test.publish_calibration");
  const fe::Result<fe::GraphRevision> prepare = prepare_graph.build();
  REQUIRE_MESSAGE(prepare.ok(), prepare.status().to_string());

  fe::NodeOptions source;
  source.config = sim_config();
  fe::NodeOptions detect;
  detect.config = workers_config(0);
  fe::NodeOptions recon;
  // A file that does not exist: prepare() would fail if the node read it.
  recon.config = path_config(dir.file("absent.bin"));
  fe::GraphBuilder main_graph("main", registry);
  main_graph.add_node("sim", std::string(fe::scanner::kSimSourceType), source)
      .add_node("detect", std::string(fe::scanner::kMarkerDetectType), detect)
      .add_node("markers", std::string(fe::scanner::kMarkerReconType), recon)
      .add_node("sink", "test.markers_sink")
      .connect({"sim", "frames"}, {"detect", "frames"})
      .connect({"detect", "markers2d"}, {"markers", "markers"})
      .connect({"markers", "markers3d"}, {"sink", "in"});
  const fe::Result<fe::GraphRevision> main = main_graph.build();
  REQUIRE_MESSAGE(main.ok(), main.status().to_string());

  fe::PhaseOptions prepare_options;
  prepare_options.artifacts = {
      {"calibration", "scan.calibration", 1, fe::StorageDomain::Memory, true}};
  fe::RunPlanBuilder plan("scan");
  plan.set_phase(fe::PhaseKind::Prepare, *prepare, prepare_options)
      .set_phase(fe::PhaseKind::Main, *main)
      .add_binding(fe::PhaseBinding::artifact(fe::PhaseKind::Prepare, "calibration",
                                              fe::PhaseKind::Main, "calibration",
                                              prepare_options.artifacts[0]));
  const fe::Result<fe::RunPlan> built = plan.build();
  REQUIRE_MESSAGE(built.ok(), built.status().to_string());
  fe::EngineOptions engine_options;
  engine_options.artifact_directory = dir.path();
  fe::Result<std::unique_ptr<fe::Engine>> engine = fe::Engine::create(std::move(engine_options));
  REQUIRE(engine.ok());
  const fe::Result<fe::PlanRunResult> result = (*engine)->run_plan(*built, {});
  REQUIRE_MESSAGE(result.ok(), result.status().to_string());
  REQUIRE(result->outcome == fe::RunOutcome::Succeeded);
  const std::scoped_lock lock(centers.mutex);
  check_in_order(centers);
}
