// Bundle adjustment (bundle_adjust.h): LM + Schur + PCG on synthetic problems with a known
// solution (exact, noisy with outliers), cancellation inside an iteration, determinism, the
// fragment corrections (Kabsch and its degenerate cases), the problem built from a tracker
// export, and Finalize with a final world epoch that has no fragment (P5a finding 5).
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "flowengine_scanner/bundle_adjust.h"
#include "flowengine_scanner/camera.h"
#include "flowengine_scanner/fragments.h"
#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/ground_truth.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/mesh.h"
#include "flowengine_scanner/nodes.h"
#include "flowengine_scanner/random.h"
#include "flowengine_scanner/scan_plan.h"
#include "flowengine_scanner/simulator.h"
#include "flowengine_scanner/tracking.h"
#include "scanner_eval.h"

namespace {

using fe::scanner::BaObservation;
using fe::scanner::BaOptions;
using fe::scanner::BaProblem;
using fe::scanner::RigidTransform;
using fe::scanner::Vec2;
using fe::scanner::Vec3;

const fe::scanner::Simulator& sim() {
  static const fe::scanner::Simulator kSim = [] {
    fe::scanner::SimulatorConfig config;
    config.fps = 30;
    fe::Result<fe::scanner::Simulator> s = fe::scanner::Simulator::create(config);
    REQUIRE(s.ok());
    return std::move(s).value();
  }();
  return kSim;
}

// The true problem: `poses` keyframes along the simulator's orbit (every 4th frame) observing
// every marker in front of both cameras and inside both images, exact projections.
BaProblem true_problem(std::size_t poses) {
  const fe::scanner::StereoCalibration& cal = sim().calibration();
  BaProblem p;
  for (const fe::scanner::Marker& m : sim().markers()) {
    p.points.push_back(m.center);
  }
  for (std::size_t k = 0; k < poses; ++k) {
    const RigidTransform pose = sim().rig_pose(4 * k);
    p.poses.push_back(pose);
    for (std::size_t i = 0; i < p.points.size(); ++i) {
      const std::optional<fe::scanner::StereoPixel> px =
          fe::scanner::project_stereo(cal, pose, p.points[i]);
      if (px && fe::scanner::in_image(cal.left, px->left) &&
          fe::scanner::in_image(cal.right, px->right)) {
        p.observations.push_back(
            {static_cast<std::uint32_t>(k), static_cast<std::uint32_t>(i), px->left, px->right});
      }
    }
  }
  return p;
}

// Moves every pose but the first by about `angle_deg` and `shift_mm`, and every point by about
// `shift_mm`.
void perturb(BaProblem& p, double angle_deg, double shift_mm, std::uint64_t seed) {
  fe::scanner::Rng rng(seed);
  const auto random_vec = [&rng](double s) {
    return Vec3{s * rng.normal(), s * rng.normal(), s * rng.normal()};
  };
  for (std::size_t k = 1; k < p.poses.size(); ++k) {
    p.poses[k].rotation =
        p.poses[k].rotation * fe::scanner::so3_exp(random_vec(angle_deg * 3.14159265 / 180.0));
    p.poses[k].translation += random_vec(shift_mm);
  }
  for (Vec3& x : p.points) {
    x += random_vec(shift_mm);
  }
}

double max_point_error(const BaProblem& a, const BaProblem& b) {
  double e = 0;
  for (std::size_t i = 0; i < a.points.size(); ++i) {
    e = std::max(e, fe::scanner::norm(a.points[i] - b.points[i]));
  }
  return e;
}

double rms_point_error(const BaProblem& a, const BaProblem& b) {
  double s = 0;
  for (std::size_t i = 0; i < a.points.size(); ++i) {
    const Vec3 d = a.points[i] - b.points[i];
    s += fe::scanner::dot(d, d);
  }
  return std::sqrt(s / static_cast<double>(a.points.size()));
}

double max_pose_error(const BaProblem& a, const BaProblem& b) {
  double e = 0;
  for (std::size_t k = 0; k < a.poses.size(); ++k) {
    e = std::max(e, fe::scanner::norm(a.poses[k].translation - b.poses[k].translation));
  }
  return e;
}

// Points seen by no pose stay where they are; drop them so the comparisons see only adjusted
// values.
BaProblem observed_only(BaProblem p) {
  std::vector<std::int64_t> index(p.points.size(), -1);
  std::vector<Vec3> points;
  for (BaObservation& o : p.observations) {
    if (index[o.point] < 0) {
      index[o.point] = static_cast<std::int64_t>(points.size());
      points.push_back(p.points[o.point]);
    }
    o.point = static_cast<std::uint32_t>(index[o.point]);
  }
  p.points = std::move(points);
  return p;
}

}  // namespace

TEST_CASE("bundle adjustment recovers a perturbed exact problem (pose 0 fixed)") {
  const BaProblem truth = observed_only(true_problem(30));
  REQUIRE(truth.observations.size() > 300);
  BaProblem p = truth;
  perturb(p, 0.2, 0.3, 7);
  const fe::Result<fe::scanner::BaSummary> s =
      fe::scanner::bundle_adjust(sim().calibration(), p, BaOptions{});
  REQUIRE_MESSAGE(s.ok(), s.status().to_string());
  MESSAGE("points " << p.points.size() << ", observations " << p.observations.size()
                    << ", iterations " << s->iterations << ", pcg " << s->pcg_iterations << ", rms "
                    << s->rms_before_px << " -> " << s->rms_after_px << " px");
  CHECK(s->converged);
  CHECK(s->iterations <= 20);
  CHECK(s->rms_before_px > 1.0);
  CHECK(s->rms_after_px < 1e-6);
  CHECK(max_point_error(p, truth) < 1e-6);
  CHECK(max_pose_error(p, truth) < 1e-6);
  // The first pose is the gauge.
  // NOLINTNEXTLINE(bugprone-suspicious-memory-comparison): 12 doubles, no padding; bit-exact.
  CHECK(std::memcmp(p.poses.data(), truth.poses.data(), sizeof(RigidTransform)) == 0);
}

TEST_CASE("Huber keeps outliers from pulling the solution") {
  const BaProblem truth = observed_only(true_problem(30));
  BaProblem noisy = truth;
  fe::scanner::Rng rng(11);
  std::size_t outliers = 0;
  for (std::size_t i = 0; i < noisy.observations.size(); ++i) {
    BaObservation& o = noisy.observations[i];
    o.left = o.left + Vec2{0.05 * rng.normal(), 0.05 * rng.normal()};
    o.right = o.right + Vec2{0.05 * rng.normal(), 0.05 * rng.normal()};
    if (i % 29 == 3) {
      o.left = o.left + Vec2{12.0, -9.0};
      ++outliers;
    }
  }
  REQUIRE(outliers > 10);
  perturb(noisy, 0.1, 0.2, 3);
  BaProblem robust = noisy;
  BaProblem plain = noisy;
  BaOptions options;
  const fe::Result<fe::scanner::BaSummary> a =
      fe::scanner::bundle_adjust(sim().calibration(), robust, options);
  options.huber_px = 1e4;  // least squares
  const fe::Result<fe::scanner::BaSummary> b =
      fe::scanner::bundle_adjust(sim().calibration(), plain, options);
  REQUIRE(a.ok());
  REQUIRE(b.ok());
  const double robust_error = rms_point_error(robust, truth);
  const double plain_error = rms_point_error(plain, truth);
  MESSAGE("point error rms: Huber " << robust_error << " mm, least squares " << plain_error
                                    << " mm (" << outliers << " outliers)");
  CHECK(a->converged);
  CHECK(robust_error < 0.01);
  CHECK(robust_error < 0.5 * plain_error);
}

TEST_CASE("bundle adjustment stops inside an iteration when cancelled") {
  const BaProblem truth = observed_only(true_problem(20));
  BaProblem p = truth;
  perturb(p, 0.2, 0.3, 5);
  const BaProblem before = p;
  // Check 1: the first iteration; checks 2, 3: its first conjugate-gradient steps.
  int calls = 0;
  const fe::scanner::BaCancel cancel = [&calls] { return ++calls == 3; };
  const fe::Result<fe::scanner::BaSummary> s =
      fe::scanner::bundle_adjust(sim().calibration(), p, BaOptions{}, cancel);
  CHECK(s.status().code() == fe::StatusCode::Cancelled);
  CHECK(calls == 3);
  CHECK(max_point_error(p, before) == 0);
}

TEST_CASE("bundle adjustment is deterministic and validates its input") {
  BaProblem a = observed_only(true_problem(20));
  perturb(a, 0.2, 0.3, 9);
  BaProblem b = a;
  REQUIRE(fe::scanner::bundle_adjust(sim().calibration(), a, BaOptions{}).ok());
  REQUIRE(fe::scanner::bundle_adjust(sim().calibration(), b, BaOptions{}).ok());
  CHECK(std::memcmp(a.points.data(), b.points.data(), a.points.size() * sizeof(Vec3)) == 0);
  CHECK(std::memcmp(a.poses.data(), b.poses.data(), a.poses.size() * sizeof(RigidTransform)) == 0);

  BaOptions bad;
  bad.huber_px = 0;
  CHECK(fe::scanner::bundle_adjust(sim().calibration(), a, bad).status().code() ==
        fe::StatusCode::InvalidArgument);
  BaProblem out_of_range = a;
  out_of_range.observations[0].point = static_cast<std::uint32_t>(a.points.size());
  CHECK(
      fe::scanner::bundle_adjust(sim().calibration(), out_of_range, BaOptions{}).status().code() ==
      fe::StatusCode::InvalidArgument);
  // Nothing to adjust: the input comes back.
  BaProblem empty;
  const fe::Result<fe::scanner::BaSummary> none =
      fe::scanner::bundle_adjust(sim().calibration(), empty, BaOptions{});
  REQUIRE(none.ok());
  CHECK(none->iterations == 0);
}

TEST_CASE("fragment corrections: Kabsch on known transforms and the degenerate cases") {
  const RigidTransform t{fe::scanner::so3_exp({0.01, -0.02, 0.015}), {0.3, -0.2, 0.5}};
  std::vector<fe::scanner::FragmentMarker> markers;
  std::vector<Vec3> adjusted;
  for (std::uint32_t i = 0; i < 6; ++i) {
    const std::uint32_t row = i / 3;
    const Vec3 p{20.0 * (i % 3), 25.0 * row, 3.0 * i};
    markers.push_back({i, p, 1 + i});
    adjusted.push_back(t.apply(p));
  }
  // Marker 6 was not adjusted (it is ignored).
  markers.push_back({6, {500, 500, 500}, 3});
  const auto lookup = [&adjusted](std::uint32_t id) -> const Vec3* {
    return id < adjusted.size() ? &adjusted[id] : nullptr;
  };
  const fe::scanner::FragmentFit fit = fe::scanner::fit_fragment_correction(markers, lookup);
  CHECK(fit.fitted);
  CHECK(fit.markers == 6);
  CHECK(fit.rms_mm < 1e-9);
  for (std::size_t i = 0; i < 6; ++i) {
    CHECK(fe::scanner::norm(fit.corrected_from_world.apply(markers[i].position) - adjusted[i]) <
          1e-9);
  }
  CHECK(fit.max_shift_mm > 1.0);

  // Two adjusted markers: identity.
  const std::vector<fe::scanner::FragmentMarker> two(markers.begin(), markers.begin() + 2);
  const fe::scanner::FragmentFit few = fe::scanner::fit_fragment_correction(two, lookup);
  CHECK_FALSE(few.fitted);
  CHECK(few.markers == 2);
  CHECK(few.max_shift_mm == 0);

  // Collinear and nearly collinear (1 mm across a 60 mm line): identity.
  std::vector<fe::scanner::FragmentMarker> line;
  std::vector<Vec3> moved;
  for (std::uint32_t i = 0; i < 5; ++i) {
    const Vec3 p{15.0 * i, 0, (i % 2 == 0) ? 0.0 : 1.0};
    line.push_back({i, p, 1});
    moved.push_back(t.apply(p));
  }
  const auto line_lookup = [&moved](std::uint32_t id) -> const Vec3* { return &moved[id]; };
  CHECK_FALSE(fe::scanner::fit_fragment_correction(line, line_lookup).fitted);
  for (fe::scanner::FragmentMarker& m : line) {
    m.position.z = 0;
    moved[m.id] = t.apply(m.position);
  }
  CHECK_FALSE(fe::scanner::fit_fragment_correction(line, line_lookup).fitted);
  // ... unless the spread limit is lowered (exactly collinear still fails in kabsch()).
  CHECK_FALSE(fe::scanner::fit_fragment_correction(line, line_lookup, 0.0).fitted);
}

TEST_CASE("the problem of a tracker export; the adjusted map keeps the FEMM layout") {
  // Track 150 frames of the orbit with synthetic markers.
  fe::scanner::MarkerTracker tracker;
  for (std::uint64_t f = 0; f < 150; ++f) {
    fe::scanner::FramePose pose;
    tracker.track(scan_eval::synthetic_markers(sim(), f, f, 0.005, nullptr), pose);
  }
  fe::scanner::MarkerMapExport map{tracker.world_epoch(), tracker.markers()};
  fe::scanner::MarkerObsExport obs{tracker.world_epoch(), tracker.keyframes()};
  REQUIRE(obs.keyframes.size() >= 2);
  // A keyframe that sees too few known markers is left out.
  fe::scanner::Keyframe sparse = obs.keyframes.back();
  sparse.frame += 1000;
  sparse.observations.resize(2);
  obs.keyframes.push_back(sparse);
  // An unknown marker ID is skipped.
  obs.keyframes[0].observations[0].marker_id = 999999;

  const fe::Result<fe::scanner::BaInput> in =
      fe::scanner::build_ba_input(sim().calibration(), map, obs);
  REQUIRE(in.ok());
  CHECK(in->keyframes_skipped == 1);
  CHECK(in->observations_skipped == 3);
  CHECK(in->problem.poses.size() == obs.keyframes.size() - 1);
  CHECK(in->keyframe_index.back() == obs.keyframes.size() - 2);
  CHECK(in->observed_camera.size() == in->problem.observations.size());

  fe::scanner::BaInput adjusted = *in;
  for (Vec3& p : adjusted.problem.points) {
    p += Vec3{0.1, 0, 0};
  }
  const fe::scanner::MarkerMapExport out = fe::scanner::adjusted_map(map, adjusted);
  const std::vector<std::uint8_t> bytes = fe::scanner::encode_marker_map(out);
  const fe::Result<fe::scanner::MarkerMapExport> decoded =
      fe::scanner::decode_marker_map(bytes.data(), bytes.size());
  REQUIRE(decoded.ok());
  REQUIRE(decoded->markers.size() == map.markers.size());
  CHECK(bytes.size() == fe::scanner::encode_marker_map(map).size());
  std::size_t moved = 0;
  for (std::size_t i = 0; i < map.markers.size(); ++i) {
    CHECK(decoded->markers[i].id == map.markers[i].id);
    CHECK(decoded->markers[i].confirmed == map.markers[i].confirmed);
    CHECK(decoded->markers[i].weight == map.markers[i].weight);
    moved +=
        fe::scanner::norm(decoded->markers[i].position - map.markers[i].position) > 0.05 ? 1 : 0;
  }
  CHECK(moved == in->problem.points.size());
  const fe::scanner::MarkerObsExport kf = fe::scanner::adjusted_keyframes(obs, *in);
  CHECK(kf.keyframes.size() == obs.keyframes.size());
}

namespace {

class ScratchDir {
 public:
  ScratchDir() {
    static std::atomic<int> counter{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    path_ = std::filesystem::temp_directory_path() /
            ("fe-scan-ba-" + std::to_string(stamp) + "-" + std::to_string(counter.fetch_add(1)));
    std::filesystem::create_directories(path_);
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

 private:
  std::filesystem::path path_;
};

}  // namespace

TEST_CASE("Finalize succeeds with an empty result when the final world epoch has no fragment") {
  const ScratchDir dir;
  // A store with one fragment of epoch 0; the map and keyframes of epoch 1 (a reset at the end).
  fe::scanner::Fragment f;
  f.world_epoch = 0;
  f.frames = 1;
  fe::scanner::FragmentBlock block;
  block.records.push_back(fe::scanner::make_record({1, 1, 1}, {0, 0, 1}, 1, block.coord, 0.5));
  f.blocks.push_back(block);
  fe::scanner::FragmentStoreWriter writer;
  REQUIRE(writer.open(dir.file("store.bin")).ok());
  const std::vector<std::uint8_t> payload = fe::scanner::encode_fragment(f);
  REQUIRE(writer.append(payload.data(), payload.size()).ok());
  REQUIRE(writer.finish().ok());
  REQUIRE(
      fe::scanner::write_file(dir.file("map.bin"), fe::scanner::encode_marker_map({1, {}})).ok());
  REQUIRE(
      fe::scanner::write_file(dir.file("obs.bin"), fe::scanner::encode_marker_obs({1, {}})).ok());
  REQUIRE(fe::scanner::write_file(dir.file("cal.bin"),
                                  fe::scanner::encode_calibration(sim().calibration()))
              .ok());

  fe::NodeRegistry registry;
  REQUIRE(fe::scanner::register_all(registry).ok());
  fe::scanner::FinalizeGraphOptions options;
  options.bundle_adjust_config.set("marker_map_path", dir.file("map.bin"));
  options.bundle_adjust_config.set("marker_obs_path", dir.file("obs.bin"));
  options.bundle_adjust_config.set("store_path", dir.file("store.bin"));
  options.bundle_adjust_config.set("calibration_path", dir.file("cal.bin"));
  options.merge_config.set("store_path", dir.file("store.bin"));
  options.outlier_config.set("path", dir.file("cloud.ply"));
  options.mesher_config.set("path", dir.file("mesh.ply"));
  options.quality_config.set("path", dir.file("report.json"));
  const fe::Result<fe::GraphRevision> graph = fe::scanner::build_finalize_graph(registry, options);
  REQUIRE(graph.ok());
  fe::Result<std::unique_ptr<fe::Engine>> engine = fe::Engine::create();
  REQUIRE(engine.ok());
  fe::Result<std::unique_ptr<fe::GraphInstance>> instance = (*engine)->instantiate(*graph);
  REQUIRE(instance.ok());
  fe::RunOptions run_options;
  run_options.mode = fe::RunMode::FiniteBatch;
  const fe::Result<fe::RunResult> run = (*instance)->run_finite_batch(std::move(run_options));
  REQUIRE(run.ok());
  REQUIRE_MESSAGE(run->status.ok(), run->status.to_string());
  const fe::Result<std::vector<std::uint8_t>> report =
      fe::scanner::read_file(dir.file("report.json"));
  REQUIRE(report.ok());
  const std::string text(report->begin(), report->end());
  CHECK(text.find("\"final_epoch_empty\": true") != std::string::npos);
  CHECK(text.find("\"fragments_merged\": 0") != std::string::npos);
  CHECK(text.find("\"fragments_other_epochs\": 1") != std::string::npos);
  const fe::Result<fe::scanner::TriangleMesh> cloud = fe::scanner::load_ply(dir.file("cloud.ply"));
  REQUIRE(cloud.ok());
  CHECK(cloud->vertices.empty());
  const fe::Result<fe::scanner::TriangleMesh> mesh = fe::scanner::load_ply(dir.file("mesh.ply"));
  REQUIRE(mesh.ok());
  CHECK(mesh->triangles.empty());
}
