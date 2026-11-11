// Bundle adjustment (bundle_adjust.h): LM + Schur + PCG on synthetic problems with a known
// solution (exact, noisy with outliers), cancellation inside an iteration, determinism, the
// fragment corrections (Kabsch and its degenerate cases), the problem built from a tracker
// export, Finalize with a final world epoch that has no fragment (P5a finding 5), and slow
// drift along a loop over the Strip scene without images (BA and the fragment corrections
// against the identity and a per-frame correction).
#include <algorithm>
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
#include <unordered_map>
#include <utility>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "flowengine_scanner/bundle_adjust.h"
#include "flowengine_scanner/camera.h"
#include "flowengine_scanner/evaluation.h"
#include "flowengine_scanner/fragments.h"
#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/ground_truth.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/mesh.h"
#include "flowengine_scanner/nodes.h"
#include "flowengine_scanner/random.h"
#include "flowengine_scanner/recon.h"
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

// ---- Slow drift (the loop over the Strip scene, without images) ----

namespace {

struct DriftOptions {
  // Gaussian noise on both ellipse centres before triangulation (px), as test_noise_px.
  double noise_px = 0.2;
  std::uint64_t frames = 480;
  fe::scanner::FragmentOptions fragments;
};

struct DriftSolve {
  // The points against the surface (mm).
  scan_eval::Distribution cloud;
  // Per posed frame: the corrected pose against the true one, at a point 300 mm in front of
  // the camera (about the surface; the camera centre would add the lever of small rotations).
  scan_eval::Distribution pose_mm;
  std::size_t fitted = 0;
};

struct DriftResult {
  // Tracker keyframes after aligning on the first keyframe (the world frame), at the point
  // 300 mm in front: the drift before any correction.
  scan_eval::Distribution drift_mm;
  std::size_t lost = 0;
  std::uint64_t first_lost = 0;
  // Frames relocalized above max_residual_mm and kept for the pose only; the largest error of
  // their poses (300 mm in front, start-aligned as drift_mm); their markers matched to a map
  // marker that stands for another scene marker; pose-only frames
  // that changed the map or the keyframes.
  std::size_t pose_only = 0;
  double pose_only_error_mm = 0;
  std::size_t pose_only_wrong_ids = 0;
  std::size_t pose_only_map_changes = 0;
  std::size_t keyframes = 0;
  std::size_t fragments = 0;
  std::size_t records = 0;
  bool converged = false;
  // Identity corrections, BA with one rigid correction per fragment (the fragment records),
  // and BA with one correction per frame (each frame's markers fitted to the adjusted map; the
  // frame's own points): the bound a correction inside fragments could reach.
  DriftSolve identity;
  DriftSolve lm;
  DriftSolve per_frame;
};

const fe::scanner::Simulator& strip_sim() {
  static const fe::scanner::Simulator kSim = [] {
    fe::scanner::SimulatorConfig config;
    config.scene = fe::scanner::ScenePreset::Strip;
    config.trajectory.kind = fe::scanner::TrajectoryKind::Loop;
    config.fps = 15;
    config.markers.min_spacing_mm = 40;
    fe::Result<fe::scanner::Simulator> s = fe::scanner::Simulator::create(config);
    REQUIRE(s.ok());
    return std::move(s).value();
  }();
  return kSim;
}

const fe::scanner::MeshDistance& strip_surface() {
  static const fe::scanner::MeshDistance kSurface(strip_sim().mesh());
  return kSurface;
}

Vec3 ahead(const RigidTransform& world_from_camera) {
  return world_from_camera.apply(Vec3{0, 0, 300});
}

// The markers frame `f` sees, their ellipse centres (zero axes: BA uses them as they are)
// moved by noise_px and triangulated, as scan.marker_recon with test_noise_px. `scene_ids`
// gets the scene marker index of each.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): frame number and noise (px).
fe::scanner::Markers3D noisy_markers(std::uint64_t f, double noise_px,
                                     std::vector<std::size_t>& scene_ids) {
  const fe::scanner::Simulator& s = strip_sim();
  const fe::scanner::StereoCalibration& cal = s.calibration();
  const RigidTransform left_from_world = s.rig_pose(f).inverse();
  fe::scanner::Rng rng(fe::scanner::mix_seed(5, f, 0));
  fe::scanner::Markers3D out;
  out.frame = f;
  scene_ids.clear();
  for (std::size_t k = 0; k < s.markers().size(); ++k) {
    const Vec3 p = left_from_world.apply(s.markers()[k].center);
    const std::optional<Vec2> l = fe::scanner::project(cal.left, p);
    const std::optional<Vec2> r = fe::scanner::project(cal.right, cal.right_from_left.apply(p));
    if (!l || !r || !fe::scanner::in_image(cal.left, *l) || !fe::scanner::in_image(cal.right, *r)) {
      continue;
    }
    fe::scanner::Marker3D marker;
    marker.left.center = *l + Vec2{noise_px * rng.normal(), noise_px * rng.normal()};
    marker.right.center = *r + Vec2{noise_px * rng.normal(), noise_px * rng.normal()};
    const fe::Result<Vec2> left_n = fe::scanner::pixel_to_normalized(cal.left, marker.left.center);
    const fe::Result<Vec2> right_n =
        fe::scanner::pixel_to_normalized(cal.right, marker.right.center);
    if (left_n.ok() && right_n.ok() &&
        fe::scanner::triangulate_midpoint(cal.right_from_left, *left_n, *right_n, marker.center)) {
      out.markers.push_back(marker);
      scene_ids.push_back(k);
    }
  }
  return out;
}

// Exact surface points of frame `f` (left camera frame) on a 16 x 12 grid of pixels.
fe::scanner::Points3D surface_points(std::uint64_t f) {
  const fe::scanner::Simulator& s = strip_sim();
  const fe::scanner::CameraIntrinsics& left = s.calibration().left;
  const RigidTransform world_from_left = s.rig_pose(f);
  fe::scanner::Points3D out;
  out.frame = f;
  for (int j = 0; j < 12; ++j) {
    for (int i = 0; i < 16; ++i) {
      const fe::Result<Vec3> ray = fe::scanner::unproject(
          left, {(i + 0.5) * left.width / 16.0, (j + 0.5) * left.height / 12.0});
      if (!ray.ok()) {
        continue;
      }
      const std::optional<fe::scanner::RayHit> hit = s.bvh().intersect(
          world_from_left.translation, world_from_left.apply_direction(*ray), 0, 1e4);
      if (hit) {
        out.points.push_back({*ray * hit->t, 0, 0});
      }
    }
  }
  return out;
}

void drain(fe::scanner::FragmentFusion& fusion, std::vector<fe::scanner::Fragment>& out) {
  fe::scanner::Fragment f;
  while (fusion.finish_step(static_cast<std::size_t>(-1), f)) {
    out.push_back(std::move(f));
  }
}

using Adjusted = std::unordered_map<std::uint32_t, Vec3>;

// The correction of a fragment, or of one frame (its markers in world coordinates); the
// identity for an empty `adjusted` (the identity solver).
fe::scanner::FragmentFit correction(const std::vector<fe::scanner::FragmentMarker>& markers,
                                    const Adjusted& adjusted) {
  if (adjusted.empty()) {
    return {};
  }
  return fe::scanner::fit_fragment_correction(
      markers, [&adjusted](std::uint32_t id) -> const Vec3* {
        const auto found = adjusted.find(id);
        return found == adjusted.end() ? nullptr : &found->second;
      });
}

// World -> truth: the keyframes (the solver's own) aligned with their true poses.
RigidTransform truth_from_world(const std::vector<fe::scanner::Keyframe>& keyframes) {
  std::vector<RigidTransform> estimates;
  std::vector<RigidTransform> truths;
  for (const fe::scanner::Keyframe& k : keyframes) {
    estimates.push_back(k.world_from_camera);
    truths.push_back(strip_sim().rig_pose(k.frame));
  }
  const fe::Result<RigidTransform> t = fe::scanner::align_trajectory(estimates, truths);
  REQUIRE(t.ok());
  return *t;
}

void add_pose(const RigidTransform& truth_from_camera, std::uint64_t frame, DriftSolve& out) {
  out.pose_mm.add(fe::scanner::norm(ahead(truth_from_camera) - ahead(strip_sim().rig_pose(frame))));
}

// One correction per fragment: the fragment records and the poses of its frames.
DriftSolve per_fragment(const std::vector<fe::scanner::Fragment>& fragments,
                        const Adjusted& adjusted,
                        const std::vector<fe::scanner::Keyframe>& keyframes,
                        const std::vector<fe::scanner::PosedFrame>& frames) {
  const RigidTransform to_truth = truth_from_world(keyframes);
  DriftSolve out;
  for (const fe::scanner::Fragment& f : fragments) {
    const fe::scanner::FragmentFit fit = correction(f.markers, adjusted);
    out.fitted += fit.fitted ? 1 : 0;
    const RigidTransform truth_from_fragment = to_truth * fit.corrected_from_world;
    for (const fe::scanner::FragmentBlock& b : f.blocks) {
      for (const fe::scanner::FragmentRecord& r : b.records) {
        const Vec3 p = fe::scanner::decode_record(r, b.coord, f.voxel_mm).position;
        Vec3 normal;
        out.cloud.add(strip_surface().distance(truth_from_fragment.apply(p), normal, 12));
      }
    }
    for (const fe::scanner::PosedFrame& frame : frames) {
      const fe::scanner::FramePose& pose = frame.pose;
      if (pose.status != fe::scanner::TrackingStatus::Lost && pose.frame >= f.first_frame &&
          pose.frame <= f.last_frame) {
        add_pose(truth_from_fragment * pose.world_from_camera, pose.frame, out);
      }
    }
  }
  return out;
}

// One correction per frame, applied to the frame's own points.
DriftSolve per_frame(const Adjusted& adjusted, const std::vector<fe::scanner::Keyframe>& keyframes,
                     const std::vector<fe::scanner::PosedFrame>& frames) {
  const RigidTransform to_truth = truth_from_world(keyframes);
  DriftSolve out;
  for (const fe::scanner::PosedFrame& frame : frames) {
    const fe::scanner::FramePose& pose = frame.pose;
    if (pose.status == fe::scanner::TrackingStatus::Lost) {
      continue;
    }
    std::vector<fe::scanner::FragmentMarker> markers;
    for (std::size_t i = 0; i < pose.marker_ids.size(); ++i) {
      if (pose.marker_ids[i] != fe::scanner::kNoMarkerId) {
        markers.push_back(
            {pose.marker_ids[i], pose.world_from_camera.apply(frame.markers.markers[i].center), 1});
      }
    }
    const fe::scanner::FragmentFit fit = correction(markers, adjusted);
    out.fitted += fit.fitted ? 1 : 0;
    const RigidTransform truth_from_camera =
        to_truth * fit.corrected_from_world * pose.world_from_camera;
    for (const fe::scanner::LaserPoint3D& p : frame.points.points) {
      Vec3 normal;
      out.cloud.add(strip_surface().distance(truth_from_camera.apply(p.point), normal, 12));
    }
    add_pose(truth_from_camera, pose.frame, out);
  }
  return out;
}

bool same_map(const std::vector<fe::scanner::MapMarker>& a,
              const std::vector<fe::scanner::MapMarker>& b) {
  return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const auto& x, const auto& y) {
    return x.position.x == y.position.x && x.position.y == y.position.y &&
           x.position.z == y.position.z && x.weight == y.weight &&
           x.observations == y.observations && x.confirmed == y.confirmed;
  });
}

// Tracking, fragments, BA and the three correction schemes of one loop.
DriftResult run_drift(const DriftOptions& options) {
  const fe::scanner::Simulator& s = strip_sim();
  fe::scanner::MarkerTracker tracker;
  fe::scanner::FragmentFusion fusion(options.fragments);
  std::vector<fe::scanner::Fragment> fragments;
  std::vector<fe::scanner::PosedFrame> frames;
  DriftResult result;
  // (map marker ID, scene marker index) of every marker a pose-only frame matched.
  std::vector<std::pair<std::uint32_t, std::size_t>> pose_only_matches;
  std::vector<std::uint64_t> pose_only_frames;
  std::vector<std::size_t> scene_ids;
  for (std::uint64_t f = 0; f < options.frames; ++f) {
    fe::scanner::PosedFrame frame;
    frame.markers = noisy_markers(f, options.noise_px, scene_ids);
    frame.points = surface_points(f);
    const std::vector<fe::scanner::MapMarker> map_before = tracker.markers();
    const std::size_t keyframes_before = tracker.keyframes().size();
    fe::scanner::TrackingStats stats;
    tracker.track(frame.markers, frame.pose, &stats);
    if (frame.pose.status == fe::scanner::TrackingStatus::Lost && result.lost++ == 0) {
      result.first_lost = f;
    }
    const bool pose_only = stats.path == fe::scanner::TrackingPath::RelocalizedPoseOnly;
    if (pose_only) {
      ++result.pose_only;
      pose_only_frames.push_back(f);
      result.pose_only_map_changes += same_map(map_before, tracker.markers()) &&
                                              keyframes_before == tracker.keyframes().size() &&
                                              !frame.pose.keyframe
                                          ? 0
                                          : 1;
    }
    for (std::size_t i = 0; pose_only && i < scene_ids.size(); ++i) {
      if (frame.pose.marker_ids[i] != fe::scanner::kNoMarkerId) {
        pose_only_matches.emplace_back(frame.pose.marker_ids[i], scene_ids[i]);
      }
    }
    fusion.add(frame, static_cast<std::int64_t>(static_cast<double>(f) * 1e9 / s.config().fps));
    drain(fusion, fragments);
    frames.push_back(std::move(frame));
  }
  fusion.close();
  drain(fusion, fragments);
  result.fragments = fragments.size();
  for (const fe::scanner::Fragment& f : fragments) {
    result.records += f.record_count();
  }
  const fe::scanner::MarkerMapExport map{tracker.world_epoch(), tracker.markers()};
  const fe::scanner::MarkerObsExport obs{tracker.world_epoch(), tracker.keyframes()};
  result.keyframes = obs.keyframes.size();
  REQUIRE(!obs.keyframes.empty());
  const RigidTransform anchor =
      s.rig_pose(obs.keyframes.front().frame) * obs.keyframes.front().world_from_camera.inverse();
  for (const fe::scanner::Keyframe& k : obs.keyframes) {
    result.drift_mm.add(
        fe::scanner::norm(ahead(anchor * k.world_from_camera) - ahead(s.rig_pose(k.frame))));
  }
  // A map marker stands for the scene marker nearest to it (start-aligned: the drift is below
  // 1 mm, the markers are at least 40 mm apart).
  for (const auto& [id, scene] : pose_only_matches) {
    const Vec3 p = anchor.apply(map.markers[id].position);
    std::size_t nearest = 0;
    for (std::size_t k = 1; k < s.markers().size(); ++k) {
      if (fe::scanner::norm(s.markers()[k].center - p) <
          fe::scanner::norm(s.markers()[nearest].center - p)) {
        nearest = k;
      }
    }
    result.pose_only_wrong_ids += nearest != scene ? 1 : 0;
  }
  for (const std::uint64_t f : pose_only_frames) {
    result.pose_only_error_mm = std::max(
        result.pose_only_error_mm,
        fe::scanner::norm(ahead(anchor * frames[f].pose.world_from_camera) - ahead(s.rig_pose(f))));
  }
  result.identity = per_fragment(fragments, {}, obs.keyframes, frames);

  fe::Result<fe::scanner::BaInput> in = fe::scanner::build_ba_input(s.calibration(), map, obs);
  REQUIRE(in.ok());
  const fe::Result<fe::scanner::BaSummary> summary =
      fe::scanner::bundle_adjust(s.calibration(), in->problem, BaOptions{});
  REQUIRE(summary.ok());
  result.converged = summary->converged;
  Adjusted adjusted;
  for (std::size_t i = 0; i < in->map_index.size(); ++i) {
    adjusted.emplace(map.markers[in->map_index[i]].id, in->problem.points[i]);
  }
  const std::vector<fe::scanner::Keyframe> keyframes =
      fe::scanner::adjusted_keyframes(obs, *in).keyframes;
  result.lm = per_fragment(fragments, adjusted, keyframes, frames);
  result.per_frame = per_frame(adjusted, keyframes, frames);
  return result;
}

std::string describe(const DriftSolve& d) {
  return "cloud rms " + std::to_string(d.cloud.rms()) + " p95 " +
         std::to_string(d.cloud.quantile(0.95)) + ", pose rms " + std::to_string(d.pose_mm.rms()) +
         " max " + std::to_string(d.pose_mm.max()) + " (" + std::to_string(d.fitted) + " fitted)";
}

void print_drift(const std::string& label, const DriftResult& r) {
  MESSAGE(label << ": lost " << r.lost << " (first " << r.first_lost << "), pose only "
                << r.pose_only << " (max error " << r.pose_only_error_mm << " mm), keyframes "
                << r.keyframes << ", fragments " << r.fragments << ", records " << r.records
                << ", converged " << r.converged << "; drift max " << r.drift_mm.max()
                << " mm, last keyframe " << r.drift_mm.values.back() << " mm\n  identity: "
                << describe(r.identity) << "\n  lm per fragment: " << describe(r.lm)
                << "\n  lm per frame: " << describe(r.per_frame));
}

}  // namespace

// A 1.8 m loop over the Strip scene (40 mm marker spacing, about 15 markers per frame) back
// over its start, with 0.15 px of noise on the ellipse centres: the incremental map drifts by
// about 0.4 mm. BA with one rigid correction per fragment must remove most of it, and come
// within a few percent of correcting every frame on its own (the residual drift inside a
// fragment is small). Measured: drift 0.377 mm; cloud rms identity 0.111, lm 0.047, per frame
// 0.046 mm; pose rms 0.223 -> 0.041 mm.
TEST_CASE("slow drift along a loop: BA and the fragment corrections remove it") {
  DriftOptions options;
  options.noise_px = 0.15;
  const DriftResult r = run_drift(options);
  print_drift("0.15 px", r);
  CHECK(r.lost == 0);
  CHECK(r.pose_only == 0);
  CHECK(r.converged);
  CHECK(r.drift_mm.max() > 0.25);
  CHECK(r.identity.cloud.rms() > 0.08);
  CHECK(r.lm.fitted == r.fragments);
  CHECK(r.lm.cloud.rms() < 0.06);
  CHECK(r.lm.cloud.rms() < 0.5 * r.identity.cloud.rms());
  CHECK(r.lm.pose_mm.rms() < 0.06);
  CHECK(r.lm.pose_mm.rms() < 0.25 * r.identity.pose_mm.rms());
  CHECK(r.lm.pose_mm.max() < 0.15);
  CHECK(r.lm.cloud.rms() < 1.1 * r.per_frame.cloud.rms());
}

// With 0.2 px the drift (about 0.54 mm) reaches the tracker's gates when the loop closes: the
// frames that see the start's markers again do not fit within max_residual_mm (33 of 480 were
// lost from frame 394 before the pose-only acceptance; relocalization had found each one's
// correct pose: 12 to 19 inliers, the next hypothesis at most 5, residual 0.152 to 0.203 mm).
// They are now relocalized for the pose only: no frame is lost, their poses are within the
// drift of the truth, every marker they match is the right one, and they leave the map and
// the keyframes as they were. Measured: 29 pose-only frames, max error 0.52 mm.
TEST_CASE("slow drift at loop closure: relocalized for the pose only, the result stays corrected") {
  DriftOptions options;
  options.noise_px = 0.2;
  const DriftResult r = run_drift(options);
  print_drift("0.2 px", r);
  CHECK(r.lost == 0);
  CHECK(r.pose_only > 20);
  CHECK(r.pose_only_error_mm < 1.5 * r.drift_mm.max());
  CHECK(r.pose_only_wrong_ids == 0);
  CHECK(r.pose_only_map_changes == 0);
  CHECK(r.converged);
  CHECK(r.lm.cloud.rms() < 0.08);
  CHECK(r.lm.cloud.rms() < 0.5 * r.identity.cloud.rms());
  CHECK(r.lm.pose_mm.max() < 0.15);
}
