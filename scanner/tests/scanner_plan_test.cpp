// The laser_scan Run Plan (scan_plan.h) end to end on synthetic tracking inputs: the Main
// freeze exports, Finalize's artifacts, Engine::rerun_phase, a failing Finalize, missing and
// corrupt artifacts, and a cancel during Finalize.
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "flowengine_scanner/fragments.h"
#include "flowengine_scanner/ground_truth.h"
#include "flowengine_scanner/mesh.h"
#include "flowengine_scanner/nodes.h"
#include "flowengine_scanner/payloads.h"
#include "flowengine_scanner/scan_plan.h"
#include "flowengine_scanner/simulator.h"
#include "flowengine_scanner/tracking.h"
#include "scanner_eval.h"

namespace {

using fe::PhaseKind;
using fe::scanner::Vec3;

class ScratchDir {
 public:
  ScratchDir() {
    static std::atomic<int> counter{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    std::error_code error;
    do {
      path_ = std::filesystem::temp_directory_path() / ("fe-scan-plan-" + std::to_string(stamp) +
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

fe::Packet bytes_packet(std::uint64_t sequence, std::int64_t time_ns,
                        const std::vector<std::uint8_t>& bytes) {
  static const fe::BufferPool pool = [] {
    fe::BufferPoolOptions options;
    options.name = "plan-test";
    options.size_classes.push_back({std::size_t{1} << 16U, 1024, 0});
    fe::Result<fe::BufferPool> p = fe::BufferPool::create(std::move(options));
    REQUIRE(p.ok());
    return std::move(p).value();
  }();
  fe::Result<fe::WritableLease> lease = pool.acquire(bytes.size());
  REQUIRE(lease.ok());
  std::copy(bytes.begin(), bytes.end(), reinterpret_cast<std::uint8_t*>(lease->data()));
  fe::Packet packet;
  packet.header().sequence = sequence;
  packet.header().event_time_ns = time_ns;
  REQUIRE(packet.add_payload(fe::BufferView(std::move(lease).value().publish())).ok());
  return packet;
}

// Tracking inputs for `count` frames of the simulator's trajectory: markers from the truth
// (0.005 mm noise) and the test part's surface where a 30 x 30 grid of rays from the left
// camera hits it.
struct Inputs {
  std::vector<fe::Packet> points;
  std::vector<fe::Packet> markers;
};

const Inputs& inputs() {
  static const Inputs kInputs = [] {
    fe::scanner::SimulatorConfig config;
    config.fps = 30;
    const fe::Result<fe::scanner::Simulator> sim = fe::scanner::Simulator::create(config);
    REQUIRE(sim.ok());
    const fe::scanner::Bvh bvh(sim->mesh());
    Inputs in;
    constexpr std::uint64_t kFrames = 60;
    constexpr std::int64_t kFrameNs = 33'333'333;
    for (std::uint64_t i = 0; i < kFrames; ++i) {
      const fe::scanner::RigidTransform world_from_left = sim->rig_pose(i);
      const fe::scanner::RigidTransform left_from_world = world_from_left.inverse();
      fe::scanner::Points3D points;
      points.frame = i;
      for (int v = 0; v < 30; ++v) {
        for (int u = 0; u < 30; ++u) {
          const Vec3 d =
              world_from_left.apply_direction(Vec3{-0.15 + (0.01 * u), -0.15 + (0.01 * v), 1.0});
          const auto hit = bvh.intersect(world_from_left.translation, d, 1e-6, 1e6);
          if (hit) {
            const Vec3 p = world_from_left.translation + (d * hit->t);
            points.points.push_back({left_from_world.apply(p), 0, 0.001});
          }
        }
      }
      const auto t = static_cast<std::int64_t>(i) * kFrameNs;
      in.points.push_back(bytes_packet(i, t, fe::scanner::encode_points3d(points)));
      in.markers.push_back(bytes_packet(
          i, t,
          fe::scanner::encode_markers3d(scan_eval::synthetic_markers(*sim, i, i, 0.005, nullptr))));
    }
    return in;
  }();
  return kInputs;
}

class PacketSource final : public fe::Node {
 public:
  explicit PacketSource(const std::vector<fe::Packet>* packets) : packets_(packets) {}

  static fe::NodeDescriptor describe(const std::string& type_id, std::string_view data_type) {
    fe::NodeDescriptor d;
    d.type_id = type_id;
    d.version = {1, 0, 0};
    d.concurrency = fe::Concurrency::dedicated_thread();
    d.outputs.push_back(fe::PortDescriptor::of("out", std::string(data_type)));
    return d;
  }

  fe::Status start(fe::LifecycleContext& /*ctx*/) override {
    next_ = 0;
    return {};
  }

  fe::Status process(fe::ProcessContext& ctx) override {
    if (next_ < packets_->size()) {
      return ctx.emit(0, (*packets_)[next_++]);
    }
    ctx.source_done();
    return {};
  }

 private:
  const std::vector<fe::Packet>* packets_;
  std::size_t next_ = 0;
};

// A Finalize source that fails at once, or (hold) keeps the phase running until it is canceled.
std::atomic<bool> g_holding{false};

class TestFinalizeSource final : public fe::Node {
 public:
  explicit TestFinalizeSource(bool hold) : hold_(hold) {}

  static fe::NodeDescriptor describe(const std::string& type_id) {
    fe::NodeDescriptor d;
    d.type_id = type_id;
    d.version = {1, 0, 0};
    d.outputs.push_back(fe::PortDescriptor::of("out", "test.none"));
    return d;
  }

  fe::Status process(fe::ProcessContext& ctx) override {
    if (!hold_) {
      return fe::internal_error("finalize exploded");
    }
    g_holding.store(true);
    if (cancelled_.load() || ctx.phase().cancelled()) {
      return {fe::StatusCode::Cancelled, "cancelled"};
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return {};
  }

  void on_cancel() noexcept override { cancelled_.store(true); }

 private:
  bool hold_;
  std::atomic<bool> cancelled_{false};
};

fe::NodeRegistry& registry() {
  static fe::NodeRegistry r;
  static const bool registered = [] {
    REQUIRE(fe::scanner::register_all(r).ok());
    REQUIRE(
        r.register_node(PacketSource::describe("test.points", fe::scanner::kPoints3DDataType), [] {
           return std::make_unique<PacketSource>(&inputs().points);
         }).ok());
    REQUIRE(r.register_node(PacketSource::describe("test.markers", fe::scanner::kMarkers3DDataType),
                            [] { return std::make_unique<PacketSource>(&inputs().markers); })
                .ok());
    REQUIRE(r.register_node(TestFinalizeSource::describe("test.fail"), [] {
               return std::make_unique<TestFinalizeSource>(false);
             }).ok());
    REQUIRE(r.register_node(TestFinalizeSource::describe("test.hold"), [] {
               return std::make_unique<TestFinalizeSource>(true);
             }).ok());
    return true;
  }();
  REQUIRE(registered);
  return r;
}

// Main: the synthetic sources -> tracking -> fragment_fusion -> fragment_store.
fe::GraphRevision main_graph() {
  static const fe::GraphRevision kGraph = [] {
    fe::NodeOptions fusion;
    fusion.config.set("max_duration_ms", std::int64_t{300});
    const fe::EdgeOptions block = fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 2);
    fe::GraphBuilder builder("test_main", registry());
    builder.add_node("points", "test.points")
        .add_node("markers", "test.markers")
        .add_node("tracking", std::string(fe::scanner::kTrackingType))
        .add_node("fragment_fusion", std::string(fe::scanner::kFragmentFusionType), fusion)
        .add_node("fragment_store", std::string(fe::scanner::kFragmentStoreType))
        .connect({"points", "out"}, {"tracking", "points3d"}, block)
        .connect({"markers", "out"}, {"tracking", "markers3d"}, block)
        .connect({"tracking", "posed_frame"}, {"fragment_fusion", "posed_frame"}, block)
        .connect({"fragment_fusion", "fragment"}, {"fragment_store", "fragment"}, block);
    fe::Result<fe::GraphRevision> graph = builder.build();
    REQUIRE_MESSAGE(graph.ok(), graph.status().to_string());
    return std::move(graph).value();
  }();
  return kGraph;
}

fe::RunPlan plan_with(fe::GraphRevision finalize) {
  fe::Result<fe::RunPlan> plan =
      fe::scanner::scan_plan_from_graphs("test_scan", main_graph(), std::move(finalize));
  REQUIRE_MESSAGE(plan.ok(), plan.status().to_string());
  return std::move(plan).value();
}

// The simulator's calibration in a file for bundle_adjust (the process's lifetime).
const std::string& calibration_path() {
  static const ScratchDir kDir;
  static const std::string kPath = [] {
    fe::scanner::SimulatorConfig config;
    const fe::Result<fe::scanner::Simulator> sim = fe::scanner::Simulator::create(config);
    REQUIRE(sim.ok());
    const std::string path = kDir.path() + "/calibration.bin";
    REQUIRE(
        fe::scanner::write_file(path, fe::scanner::encode_calibration(sim->calibration())).ok());
    return path;
  }();
  return kPath;
}

fe::RunPlan scan_plan() {
  fe::scanner::FinalizeGraphOptions options;
  options.bundle_adjust_config.set("calibration_path", calibration_path());
  fe::Result<fe::GraphRevision> finalize = fe::scanner::build_finalize_graph(registry(), options);
  REQUIRE_MESSAGE(finalize.ok(), finalize.status().to_string());
  return plan_with(std::move(finalize).value());
}

// A Finalize graph of one test source.
fe::RunPlan plan_with_source(const std::string& type) {
  fe::GraphBuilder builder("test_finalize", registry());
  builder.add_node("extra", type);
  fe::Result<fe::GraphRevision> graph = builder.build();
  REQUIRE(graph.ok());
  return plan_with(std::move(graph).value());
}

std::unique_ptr<fe::Engine> make_engine(const ScratchDir& dir) {
  fe::EngineOptions options;
  options.artifact_directory = dir.path();
  fe::Result<std::unique_ptr<fe::Engine>> engine = fe::Engine::create(options);
  REQUIRE(engine.ok());
  return std::move(engine).value();
}

std::vector<std::uint8_t> artifact_bytes(const fe::PhaseResult& phase, std::string_view name) {
  const auto found = phase.artifacts.find(name);
  REQUIRE(found != phase.artifacts.end());
  fe::Result<std::vector<std::uint8_t>> bytes = fe::scanner::read_file(found->second.info().uri);
  REQUIRE(bytes.ok());
  return std::move(bytes).value();
}

const std::vector<std::string_view>& finalize_artifacts() {
  static const std::vector<std::string_view> kNames = {
      fe::scanner::kMarkerMapFinalArtifact, fe::scanner::kFinalCloudArtifact,
      fe::scanner::kFinalMeshArtifact, fe::scanner::kReportArtifact};
  return kNames;
}

// The rerun's outcome and root cause, whether the engine refused it or it failed.
fe::Status rerun_status(fe::Engine& engine, const fe::Run& source, fe::RerunOptions options = {}) {
  fe::Result<std::unique_ptr<fe::Run>> rerun =
      engine.rerun_phase(source, PhaseKind::Finalize, std::move(options));
  if (!rerun.ok()) {
    return rerun.status();
  }
  fe::Result<fe::PlanRunResult> result = (*rerun)->wait();
  REQUIRE(result.ok());
  return result->status;
}

}  // namespace

TEST_CASE("laser_scan freezes Main, finalizes, and reruns Finalize byte-identically") {
  const ScratchDir dir;
  const std::unique_ptr<fe::Engine> engine = make_engine(dir);
  fe::Result<std::unique_ptr<fe::Run>> run = engine->start_run(scan_plan(), {});
  REQUIRE(run.ok());
  fe::Result<fe::PlanRunResult> result = (*run)->wait();
  REQUIRE(result.ok());
  REQUIRE_MESSAGE(result->outcome == fe::RunOutcome::Succeeded, result->status.to_string());
  const fe::PhaseResult& main = *result->phase(PhaseKind::Main);
  CHECK(main.freeze.has_value());

  // Main's exports: the tracker's state and a finished fragment store.
  const std::vector<std::uint8_t> map = artifact_bytes(main, fe::scanner::kMarkerMapArtifact);
  const fe::Result<fe::scanner::MarkerMapExport> markers =
      fe::scanner::decode_marker_map(map.data(), map.size());
  REQUIRE(markers.ok());
  CHECK(markers->markers.size() >= 4);
  const std::vector<std::uint8_t> obs = artifact_bytes(main, fe::scanner::kMarkerObsArtifact);
  const fe::Result<fe::scanner::MarkerObsExport> keyframes =
      fe::scanner::decode_marker_obs(obs.data(), obs.size());
  REQUIRE(keyframes.ok());
  CHECK(!keyframes->keyframes.empty());
  const fe::Result<fe::scanner::FragmentStoreReader> store = fe::scanner::FragmentStoreReader::open(
      main.artifacts.at(std::string(fe::scanner::kFragmentStoreArtifact)).info().uri);
  REQUIRE_MESSAGE(store.ok(), store.status().to_string());
  // 2 s of frames, fragments of at most 300 ms.
  CHECK(store->index().size() >= 6);
  for (const auto& [name, artifact] : main.artifacts) {
    CHECK(artifact.info().freeze.has_value());
  }

  // Finalize's artifacts.
  const fe::PhaseResult& finalize = *result->phase(PhaseKind::Finalize);
  REQUIRE(finalize.artifacts.size() == 4);
  // marker_map_final: the same markers (IDs, flags, counts) at adjusted positions.
  const std::vector<std::uint8_t> final_map =
      artifact_bytes(finalize, fe::scanner::kMarkerMapFinalArtifact);
  const fe::Result<fe::scanner::MarkerMapExport> adjusted =
      fe::scanner::decode_marker_map(final_map.data(), final_map.size());
  REQUIRE(adjusted.ok());
  REQUIRE(adjusted->markers.size() == markers->markers.size());
  for (std::size_t i = 0; i < adjusted->markers.size(); ++i) {
    CHECK(adjusted->markers[i].id == markers->markers[i].id);
    CHECK(adjusted->markers[i].confirmed == markers->markers[i].confirmed);
    CHECK(adjusted->markers[i].observations == markers->markers[i].observations);
  }
  const std::vector<std::uint8_t> report = artifact_bytes(finalize, fe::scanner::kReportArtifact);
  const std::string text(report.begin(), report.end());
  CHECK(text.find("\"fragments\": " + std::to_string(store->index().size())) != std::string::npos);
  CHECK(text.find("\"solver\": \"lm_schur_pcg\"") != std::string::npos);
  CHECK(text.find("\"converged\": true") != std::string::npos);
  CHECK(text.find("\"rms_before_mm\": null") == std::string::npos);
  const fe::Result<fe::scanner::TriangleMesh> cloud = fe::scanner::load_ply(
      finalize.artifacts.at(std::string(fe::scanner::kFinalCloudArtifact)).info().uri);
  REQUIRE(cloud.ok());
  CHECK(cloud->vertices.size() > 1000);
  const fe::Result<fe::scanner::TriangleMesh> mesh = fe::scanner::load_ply(
      finalize.artifacts.at(std::string(fe::scanner::kFinalMeshArtifact)).info().uri);
  REQUIRE(mesh.ok());
  CHECK(!mesh->triangles.empty());

  // Rerun: Finalize alone, the same bytes in new files.
  fe::Result<std::unique_ptr<fe::Run>> rerun = engine->rerun_phase(**run, PhaseKind::Finalize, {});
  REQUIRE_MESSAGE(rerun.ok(), rerun.status().to_string());
  fe::Result<fe::PlanRunResult> again = (*rerun)->wait();
  REQUIRE(again.ok());
  REQUIRE_MESSAGE(again->outcome == fe::RunOutcome::Succeeded, again->status.to_string());
  CHECK(again->rerun_of == result->run_id);
  const fe::PhaseResult& second = *again->phase(PhaseKind::Finalize);
  for (const std::string_view name : finalize_artifacts()) {
    const fe::ArtifactInfo& a = finalize.artifacts.at(std::string(name)).info();
    const fe::ArtifactInfo& b = second.artifacts.at(std::string(name)).info();
    CHECK(a.uri != b.uri);
    CHECK(a.size == b.size);
    CHECK(a.sha256 == b.sha256);
    CHECK(artifact_bytes(second, name) == artifact_bytes(finalize, name));
  }
}

TEST_CASE(
    "a failing Finalize gives MainSucceededFinalizeFailed; a rerun with a fixed plan succeeds") {
  const ScratchDir dir;
  const std::unique_ptr<fe::Engine> engine = make_engine(dir);
  fe::Result<std::unique_ptr<fe::Run>> run = engine->start_run(plan_with_source("test.fail"), {});
  REQUIRE(run.ok());
  fe::Result<fe::PlanRunResult> result = (*run)->wait();
  REQUIRE(result.ok());
  CHECK(result->outcome == fe::RunOutcome::MainSucceededFinalizeFailed);
  CHECK(result->status.message().find("finalize exploded") != std::string_view::npos);
  CHECK(result->phase(PhaseKind::Finalize)->artifacts.empty());
  CHECK(result->phase(PhaseKind::Main)->artifacts.size() == 3);

  fe::RerunOptions options;
  options.plan = scan_plan();
  fe::Result<std::unique_ptr<fe::Run>> rerun =
      engine->rerun_phase(**run, PhaseKind::Finalize, std::move(options));
  REQUIRE_MESSAGE(rerun.ok(), rerun.status().to_string());
  fe::Result<fe::PlanRunResult> again = (*rerun)->wait();
  REQUIRE(again.ok());
  CHECK_MESSAGE(again->outcome == fe::RunOutcome::Succeeded, again->status.to_string());
  CHECK(again->phase(PhaseKind::Finalize)->artifacts.size() == 4);
}

TEST_CASE("a missing or corrupt Main artifact fails Finalize with an error naming it") {
  const ScratchDir dir;
  const std::unique_ptr<fe::Engine> engine = make_engine(dir);
  fe::Result<std::unique_ptr<fe::Run>> run = engine->start_run(scan_plan(), {});
  REQUIRE(run.ok());
  fe::Result<fe::PlanRunResult> result = (*run)->wait();
  REQUIRE(result.ok());
  REQUIRE(result->outcome == fe::RunOutcome::Succeeded);
  const fe::PhaseResult& main = *result->phase(PhaseKind::Main);
  const std::string store =
      main.artifacts.at(std::string(fe::scanner::kFragmentStoreArtifact)).info().uri;
  const std::string map =
      main.artifacts.at(std::string(fe::scanner::kMarkerMapArtifact)).info().uri;

  // A damaged footer.
  fe::Result<std::vector<std::uint8_t>> bytes = fe::scanner::read_file(store);
  REQUIRE(bytes.ok());
  std::vector<std::uint8_t> damaged = *bytes;
  damaged[damaged.size() - 2] ^= 0xFFU;
  REQUIRE(fe::scanner::write_file(store, damaged).ok());
  const fe::Status corrupt = rerun_status(*engine, **run);
  CHECK_FALSE(corrupt.ok());
  MESSAGE("corrupt store: " << corrupt.to_string());
  CHECK_MESSAGE(corrupt.message().find("fragment_store") != std::string_view::npos,
                corrupt.to_string());
  REQUIRE(fe::scanner::write_file(store, *bytes).ok());

  std::filesystem::remove(map);
  const fe::Status missing = rerun_status(*engine, **run);
  CHECK_FALSE(missing.ok());
  MESSAGE("missing marker_map: " << missing.to_string());
  CHECK_MESSAGE(missing.message().find("marker_map") != std::string_view::npos,
                missing.to_string());
}

TEST_CASE("a cancel during Finalize ends the Run Canceled without Finalize artifacts") {
  const ScratchDir dir;
  const std::unique_ptr<fe::Engine> engine = make_engine(dir);
  g_holding.store(false);
  fe::Result<std::unique_ptr<fe::Run>> run = engine->start_run(plan_with_source("test.hold"), {});
  REQUIRE(run.ok());
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  while (!g_holding.load() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  REQUIRE(g_holding.load());
  (*run)->cancel();
  fe::Result<fe::PlanRunResult> result = (*run)->wait();
  REQUIRE(result.ok());
  CHECK(result->outcome == fe::RunOutcome::Canceled);
  CHECK(result->phase(PhaseKind::Main)->state == fe::PhaseState::Succeeded);
  CHECK(result->phase(PhaseKind::Finalize)->artifacts.empty());
  for (const fe::ArtifactInfo& info : engine->artifacts().list()) {
    CHECK(info.phase == PhaseKind::Main);
  }
}

namespace {

// The scan plan with small Finalize tiles, scratch files in `work_dir` and the mesh also
// written to `mesh_path`.
fe::RunPlan tiled_plan(const std::string& work_dir, const std::string& mesh_path,
                       std::int64_t tile) {
  fe::scanner::FinalizeGraphOptions options;
  options.bundle_adjust_config.set("calibration_path", calibration_path());
  options.merge_config.set("work_dir", work_dir);
  options.merge_config.set("tile_voxels", tile);
  options.mesher_config.set("tile_points", tile);
  options.mesher_config.set("path", mesh_path);
  fe::Result<fe::GraphRevision> finalize = fe::scanner::build_finalize_graph(registry(), options);
  REQUIRE_MESSAGE(finalize.ok(), finalize.status().to_string());
  return plan_with(std::move(finalize).value());
}

// The Finalize scratch files (*.tmp) under `dir`.
std::size_t scratch_files(const std::string& dir) {
  std::size_t n = 0;
  std::error_code error;
  for (auto it = std::filesystem::recursive_directory_iterator(dir, error);
       !error && it != std::filesystem::recursive_directory_iterator(); it.increment(error)) {
    n += it->path().extension() == ".tmp" ? 1 : 0;
  }
  return n;
}

}  // namespace

TEST_CASE("Finalize removes its scratch files after a success, a failure and a cancel") {
  const ScratchDir dir;
  const std::string work = dir.path() + "/work";
  std::filesystem::create_directory(work);
  const std::unique_ptr<fe::Engine> engine = make_engine(dir);

  // Success with many tiles: the same mesh as one tile, no scratch file left.
  fe::Result<std::unique_ptr<fe::Run>> run =
      engine->start_run(tiled_plan(work, work + "/mesh.ply", 2000), {});
  REQUIRE(run.ok());
  fe::Result<fe::PlanRunResult> result = (*run)->wait();
  REQUIRE(result.ok());
  REQUIRE_MESSAGE(result->outcome == fe::RunOutcome::Succeeded, result->status.to_string());
  const fe::PhaseResult& finalize = *result->phase(PhaseKind::Finalize);
  CHECK(finalize.artifacts.size() == 4);
  const std::vector<std::uint8_t> report = artifact_bytes(finalize, fe::scanner::kReportArtifact);
  const std::string text(report.begin(), report.end());
  CHECK(text.find("\"tiles\": 1,") == std::string::npos);
  CHECK(scratch_files(dir.path()) == 0);
  fe::RerunOptions one_tile;
  one_tile.plan = tiled_plan(work, work + "/mesh1.ply", 0);
  fe::Result<std::unique_ptr<fe::Run>> rerun =
      engine->rerun_phase(**run, PhaseKind::Finalize, std::move(one_tile));
  REQUIRE(rerun.ok());
  fe::Result<fe::PlanRunResult> again = (*rerun)->wait();
  REQUIRE(again.ok());
  REQUIRE(again->outcome == fe::RunOutcome::Succeeded);
  CHECK(artifact_bytes(*again->phase(PhaseKind::Finalize), fe::scanner::kFinalMeshArtifact) ==
        artifact_bytes(finalize, fe::scanner::kFinalMeshArtifact));
  CHECK(artifact_bytes(*again->phase(PhaseKind::Finalize), fe::scanner::kFinalCloudArtifact) ==
        artifact_bytes(finalize, fe::scanner::kFinalCloudArtifact));

  // The mesh cannot be written (no such directory): the error names the mesher, the merged
  // cloud and its mask are removed.
  fe::RerunOptions failing;
  failing.plan = tiled_plan(work, dir.path() + "/missing/mesh.ply", 2000);
  const fe::Status failed = rerun_status(*engine, **run, std::move(failing));
  CHECK_FALSE(failed.ok());
  MESSAGE("unwritable mesh: " << failed.to_string());
  CHECK_MESSAGE(failed.message().find("mesher") != std::string_view::npos, failed.to_string());
  CHECK(scratch_files(dir.path()) == 0);

  // A cancel while the merge writes its scratch file (tiles of 20 voxels: thousands of tiles).
  fe::RerunOptions slow;
  slow.plan = tiled_plan(work, work + "/mesh2.ply", 20);
  fe::Result<std::unique_ptr<fe::Run>> cancelled =
      engine->rerun_phase(**run, PhaseKind::Finalize, std::move(slow));
  REQUIRE(cancelled.ok());
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  while (scratch_files(work) == 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  (*cancelled)->cancel();
  fe::Result<fe::PlanRunResult> stopped = (*cancelled)->wait();
  REQUIRE(stopped.ok());
  WARN_MESSAGE(stopped->outcome == fe::RunOutcome::Canceled,
               "Finalize ended before the cancel: " << stopped->status.to_string());
  CHECK(scratch_files(dir.path()) == 0);
}
