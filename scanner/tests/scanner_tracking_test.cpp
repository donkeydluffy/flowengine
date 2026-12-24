// MarkerTracker (flowengine_scanner/tracking.h): synthetic marker frames from the simulator's
// trajectory and scene (fast), and the full image pipeline at sigma = 2 (test suite
// "accuracy").
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include "doctest/doctest.h"
#include "flowengine_scanner/camera.h"
#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/markers.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/payloads.h"
#include "flowengine_scanner/random.h"
#include "flowengine_scanner/recon.h"
#include "flowengine_scanner/scene.h"
#include "flowengine_scanner/simulator.h"
#include "flowengine_scanner/tracking.h"
#include "scanner_eval.h"

namespace {

using fe::scanner::FramePose;
using fe::scanner::Marker3D;
using fe::scanner::Markers3D;
using fe::scanner::MarkerTracker;
using fe::scanner::RigidTransform;
using fe::scanner::TrackingOptions;
using fe::scanner::TrackingPath;
using fe::scanner::TrackingStats;
using fe::scanner::TrackingStatus;
using fe::scanner::Vec3;

constexpr double kDegPerRad = 180.0 / scan_eval::kPi;

fe::scanner::Simulator make_sim(int width, int height, double fps, double noise) {
  fe::scanner::SimulatorConfig config;
  config.scene = fe::scanner::ScenePreset::TestPart;
  config.width = width;
  config.height = height;
  config.fps = fps;
  config.noise_sigma = noise;
  fe::Result<fe::scanner::Simulator> sim = fe::scanner::Simulator::create(config);
  REQUIRE(sim.ok());
  return std::move(sim).value();
}

struct PoseError {
  double translation = 0;
  double rotation_deg = 0;
};

// Error of an estimated world_from_camera after mapping the tracker's world into the truth
// world with `truth_from_world`.
PoseError pose_error(const RigidTransform& estimate, const RigidTransform& truth,
                     const RigidTransform& truth_from_world) {
  const RigidTransform aligned = truth_from_world * estimate;
  PoseError e;
  e.translation = norm(aligned.translation - truth.translation);
  e.rotation_deg =
      norm(fe::scanner::so3_log(transpose(aligned.rotation) * truth.rotation)) * kDegPerRad;
  return e;
}

bool posed(const FramePose& pose) {
  return pose.status != TrackingStatus::Lost;
}

// Markers placed on a 9 x 9 grid (20 mm) on the plane z = 0, plus `extra` scattered ones.
std::vector<Vec3> grid_layout(double jitter_mm, std::uint64_t seed) {
  fe::scanner::Rng rng(seed);
  std::vector<Vec3> points;
  for (int i = -4; i <= 4; ++i) {
    for (int j = -4; j <= 4; ++j) {
      points.push_back({(20.0 * i) + rng.uniform(-jitter_mm, jitter_mm),
                        (20.0 * j) + rng.uniform(-jitter_mm, jitter_mm), 0});
    }
  }
  return points;
}

// A camera 300 mm above (cx, cy, 0) looking down (camera z = world -z), rotated by `yaw`.
RigidTransform camera_above(double cx, double cy, double yaw) {
  const fe::scanner::Mat3 down = fe::scanner::so3_exp({scan_eval::kPi, 0, 0});
  RigidTransform t;
  t.rotation = fe::scanner::so3_exp({0, 0, yaw}) * down;
  t.translation = {cx, cy, 300};
  return t;
}

// The world points within `radius` of (cx, cy) as a frame seen from `world_from_camera`.
Markers3D view(const std::vector<Vec3>& world, const RigidTransform& world_from_camera, double cx,
               double cy, double radius, std::uint64_t sequence) {
  const RigidTransform camera_from_world = world_from_camera.inverse();
  Markers3D out;
  out.frame = sequence;
  for (const Vec3& p : world) {
    if (std::hypot(p.x - cx, p.y - cy) <= radius) {
      Marker3D m;
      m.center = camera_from_world.apply(p);
      out.markers.push_back(m);
    }
  }
  return out;
}

}  // namespace

TEST_CASE("validate_tracking_options") {
  CHECK(fe::scanner::validate_tracking_options({}).ok());
  TrackingOptions o;
  o.min_markers = 2;
  CHECK_FALSE(fe::scanner::validate_tracking_options(o).ok());
  o = {};
  o.min_bootstrap_markers = 3;
  CHECK_FALSE(fe::scanner::validate_tracking_options(o).ok());
  o = {};
  o.inlier_mm = 2;  // 4 x inlier above the gate
  CHECK_FALSE(fe::scanner::validate_tracking_options(o).ok());
  o = {};
  o.ambiguity_ratio = 0;
  CHECK_FALSE(fe::scanner::validate_tracking_options(o).ok());
  o = {};
  o.max_residual_mm = std::nan("");
  CHECK_FALSE(fe::scanner::validate_tracking_options(o).ok());
}

TEST_CASE("the first frame defines the world and a smooth trajectory stays posed") {
  const fe::scanner::Simulator sim = make_sim(1600, 1200, 30, 0);
  MarkerTracker tracker;
  // The tracker's world is the left camera frame of frame 0.
  const RigidTransform truth_from_world = sim.rig_pose(0);
  std::map<std::uint32_t, std::uint32_t> map_to_truth;
  std::vector<std::uint32_t> ids;
  FramePose pose;
  std::size_t keyframes = 0;
  for (std::uint64_t f = 0; f < 300; ++f) {
    CAPTURE(f);
    const Markers3D frame = scan_eval::synthetic_markers(sim, f, f, 0.005, &ids);
    REQUIRE(frame.markers.size() >= 6);
    TrackingStats stats;
    tracker.track(frame, pose, &stats);
    REQUIRE(pose.status == TrackingStatus::Ok);
    CHECK(pose.frame == f);
    CHECK(pose.world_epoch == 0);
    if (f == 0) {
      CHECK(stats.path == TrackingPath::Bootstrap);
      CHECK(norm(pose.world_from_camera.translation) == 0);
    } else {
      CHECK(stats.path == TrackingPath::FastPath);
    }
    const PoseError e = pose_error(pose.world_from_camera, sim.rig_pose(f), truth_from_world);
    CHECK(e.translation < 0.05);
    CHECK(e.rotation_deg < 0.01);
    CHECK(pose.inliers >= 4);
    keyframes += pose.keyframe ? 1 : 0;
    // A map marker always stands for the same scene marker.
    REQUIRE(pose.marker_ids.size() == ids.size());
    for (std::size_t i = 0; i < ids.size(); ++i) {
      if (pose.marker_ids[i] != fe::scanner::kNoMarkerId) {
        const auto [it, inserted] = map_to_truth.emplace(pose.marker_ids[i], ids[i]);
        CHECK(it->second == ids[i]);
      }
    }
  }
  CHECK(keyframes >= 2);
  CHECK(tracker.keyframes().size() == keyframes);
  CHECK(tracker.confirmed_count() > 20);
  // Confirmed markers sit at their scene positions.
  for (const fe::scanner::MapMarker& m : tracker.markers()) {
    if (m.confirmed) {
      const auto it = map_to_truth.find(m.id);
      REQUIRE(it != map_to_truth.end());
      CHECK(norm(truth_from_world.apply(m.position) - sim.markers()[it->second].center) < 0.02);
    }
  }
}

TEST_CASE("a marker joins the map after two consistent observations") {
  const fe::scanner::Simulator sim = make_sim(1600, 1200, 30, 0);
  MarkerTracker tracker;
  FramePose pose;
  Markers3D frame = scan_eval::synthetic_markers(sim, 0, 0, 0, nullptr);
  const std::size_t n = frame.markers.size();
  tracker.track(frame, pose);
  REQUIRE(pose.status == TrackingStatus::Ok);
  CHECK(tracker.markers().size() == n);
  CHECK(tracker.confirmed_count() == 0);
  frame.frame = 1;
  tracker.track(frame, pose);
  REQUIRE(pose.status == TrackingStatus::Ok);
  CHECK(tracker.confirmed_count() == n);
  // A new marker 50 mm beyond the others, seen once: a candidate; seen again: confirmed.
  Marker3D extra;
  extra.center = frame.markers[0].center + Vec3{0, 0, 50};
  frame.markers.push_back(extra);
  frame.frame = 2;
  tracker.track(frame, pose);
  REQUIRE(pose.status == TrackingStatus::Ok);
  CHECK(pose.marker_ids.back() == fe::scanner::kNoMarkerId);
  CHECK(tracker.markers().size() == n + 1);
  CHECK(tracker.confirmed_count() == n);
  frame.frame = 3;
  tracker.track(frame, pose);
  CHECK(tracker.confirmed_count() == n + 1);
  frame.frame = 4;
  tracker.track(frame, pose);
  CHECK(pose.marker_ids.back() == n);
  // Observations that disagree by more than consistency_mm do not confirm a candidate.
  Marker3D wobbly;
  wobbly.center = frame.markers[0].center + Vec3{0, 60, 0};
  frame.markers.back() = wobbly;
  frame.frame = 5;
  tracker.track(frame, pose);
  wobbly.center = wobbly.center + Vec3{2, 0, 0};
  frame.markers.back() = wobbly;
  frame.frame = 6;
  tracker.track(frame, pose);
  CHECK(tracker.confirmed_count() == n + 1);
}

TEST_CASE("a repeated frame is not a second observation") {
  const fe::scanner::Simulator sim = make_sim(1600, 1200, 30, 0);
  MarkerTracker tracker;
  FramePose pose;
  const Markers3D frame = scan_eval::synthetic_markers(sim, 0, 7, 0, nullptr);
  tracker.track(frame, pose);
  REQUIRE(pose.status == TrackingStatus::Ok);
  // The same frame delivered again (same frame number): posed, but nothing is confirmed.
  tracker.track(frame, pose);
  CHECK(posed(pose));
  CHECK(tracker.confirmed_count() == 0);
  for (const fe::scanner::MapMarker& m : tracker.markers()) {
    CHECK(m.observations == 1);
  }
}

TEST_CASE("markers crowded by another of the same frame do not enter the map") {
  const fe::scanner::Simulator sim = make_sim(1600, 1200, 30, 0);
  MarkerTracker tracker;
  FramePose pose;
  Markers3D frame = scan_eval::synthetic_markers(sim, 0, 0, 0, nullptr);
  const std::size_t n = frame.markers.size();
  // A ghost 2 mm from marker 0 (within match_gate_mm): neither can be told apart.
  Marker3D ghost = frame.markers[0];
  ghost.center = ghost.center + Vec3{2, 0, 0};
  frame.markers.push_back(ghost);
  tracker.track(frame, pose);
  REQUIRE(pose.status == TrackingStatus::Ok);
  CHECK(tracker.markers().size() == n - 1);
  CHECK(pose.marker_ids[0] == fe::scanner::kNoMarkerId);
  CHECK(pose.marker_ids.back() == fe::scanner::kNoMarkerId);
  // Later frames without the ghost add marker 0 as a candidate, then confirm it.
  for (std::uint64_t f = 1; f <= 3; ++f) {
    tracker.track(scan_eval::synthetic_markers(sim, f, f, 0, nullptr), pose);
    REQUIRE(pose.status == TrackingStatus::Ok);
  }
  CHECK(tracker.markers().size() >= n);
  CHECK(pose.marker_ids[0] != fe::scanner::kNoMarkerId);
  // The ghost pair while tracking: no new candidate from it.
  Markers3D later = scan_eval::synthetic_markers(sim, 4, 4, 0, nullptr);
  Marker3D far = later.markers[0];
  far.center = far.center + Vec3{0, 0, 80};
  Marker3D far_ghost = far;
  far_ghost.center = far_ghost.center + Vec3{1, 0, 0};
  later.markers.push_back(far);
  later.markers.push_back(far_ghost);
  const std::size_t before = tracker.markers().size();
  tracker.track(later, pose);
  REQUIRE(pose.status == TrackingStatus::Ok);
  CHECK(tracker.markers().size() == before);
}

TEST_CASE("a frame with too many markers is lost") {
  MarkerTracker tracker;
  FramePose pose;
  TrackingStats stats;
  Markers3D frame;
  for (std::size_t i = 0; i <= fe::scanner::kMaxFrameMarkers; ++i) {
    Marker3D m;
    m.center = {static_cast<double>(i % 32) * 20, static_cast<double>(i / 32) * 20, 300};
    frame.markers.push_back(m);
  }
  tracker.track(frame, pose, &stats);
  CHECK(pose.status == TrackingStatus::Lost);
  CHECK(stats.path == TrackingPath::TooManyMarkers);
  CHECK(pose.marker_ids.size() == frame.markers.size());
  CHECK(tracker.markers().empty());
  frame.markers.resize(fe::scanner::kMaxFrameMarkers);
  tracker.track(frame, pose, &stats);
  CHECK(stats.path == TrackingPath::Bootstrap);
}

TEST_CASE("frames with fewer than four markers are lost and relocalization recovers") {
  const fe::scanner::Simulator sim = make_sim(1600, 1200, 30, 0);
  MarkerTracker tracker;
  const RigidTransform truth_from_world = sim.rig_pose(0);
  FramePose pose;
  std::uint64_t sequence = 0;
  for (; sequence < 200; ++sequence) {
    tracker.track(scan_eval::synthetic_markers(sim, sequence, sequence, 0.005, nullptr), pose);
    REQUIRE(pose.status == TrackingStatus::Ok);
  }
  const std::size_t map_size = tracker.markers().size();
  const auto check_relocalized = [&](std::uint64_t trajectory_frame) {
    TrackingStats stats;
    tracker.track(scan_eval::synthetic_markers(sim, trajectory_frame, sequence, 0.005, nullptr),
                  pose, &stats);
    CAPTURE(trajectory_frame);
    CAPTURE(stats.best_score);
    CAPTURE(stats.second_score);
    REQUIRE(pose.status == TrackingStatus::Relocalized);
    CHECK(stats.path == TrackingPath::Relocalized);
    const PoseError e =
        pose_error(pose.world_from_camera, sim.rig_pose(trajectory_frame), truth_from_world);
    CHECK(e.translation < 0.05);
    CHECK(e.rotation_deg < 0.01);
    ++sequence;
  };

  SUBCASE("three markers") {
    Markers3D few = scan_eval::synthetic_markers(sim, 200, sequence++, 0.005, nullptr);
    few.markers.resize(3);
    TrackingStats stats;
    tracker.track(few, pose, &stats);
    CHECK(pose.status == TrackingStatus::Lost);
    CHECK(stats.path == TrackingPath::TooFewMarkers);
    CHECK(pose.inliers == 0);
    CHECK(norm(pose.world_from_camera.translation) == 0);
    CHECK(std::all_of(pose.marker_ids.begin(), pose.marker_ids.end(),
                      [](std::uint32_t id) { return id == fe::scanner::kNoMarkerId; }));
    CHECK(tracker.markers().size() == map_size);
    // No previous pose now: the next frame relocalizes.
    check_relocalized(201);
  }
  SUBCASE("a jump back along the trajectory") {
    TrackingStats stats;
    check_relocalized(40);
    tracker.track(scan_eval::synthetic_markers(sim, 41, sequence++, 0.005, nullptr), pose, &stats);
    CHECK(pose.status == TrackingStatus::Ok);
    CHECK(stats.path == TrackingPath::FastPath);
  }
  SUBCASE("a gap of dropped frames") {
    // Ten frames dropped upstream: more than max_prediction_gap, so no prediction.
    sequence += 10;
    TrackingStats stats;
    tracker.track(scan_eval::synthetic_markers(sim, sequence, sequence, 0.005, nullptr), pose,
                  &stats);
    CHECK(pose.status == TrackingStatus::Relocalized);
    CHECK_FALSE(stats.fast_path_failed);
    CHECK(pose_error(pose.world_from_camera, sim.rig_pose(sequence), truth_from_world).translation <
          0.05);
  }
  SUBCASE("garbage markers never give a pose") {
    fe::scanner::Rng rng(5);
    for (int k = 0; k < 20; ++k) {
      Markers3D noise;
      noise.frame = sequence++;
      for (int i = 0; i < 25; ++i) {
        Marker3D m;
        m.center = {rng.uniform(-150, 150), rng.uniform(-150, 150), rng.uniform(200, 400)};
        noise.markers.push_back(m);
      }
      tracker.track(noise, pose);
      CHECK(pose.status == TrackingStatus::Lost);
    }
  }
}

TEST_CASE("relocalization reports a symmetric layout as lost, not as a guess") {
  TrackingOptions options;
  options.min_bootstrap_markers = 4;
  const auto run = [&](const std::vector<Vec3>& world, double radius, double cx, double cy,
                       double yaw, TrackingStats& stats) {
    MarkerTracker tracker(options);
    FramePose pose;
    const RigidTransform start = camera_above(0, 0, 0);
    // Two full views (bootstrap and confirmation), then a lost frame.
    tracker.track(view(world, start, 0, 0, 1000, 0), pose);
    REQUIRE(pose.status == TrackingStatus::Ok);
    tracker.track(view(world, camera_above(0.5, 0, 0), 0, 0, 1000, 1), pose);
    REQUIRE(pose.status == TrackingStatus::Ok);
    Markers3D two = view(world, start, 0, 0, 1000, 2);
    two.markers.resize(2);
    tracker.track(two, pose);
    REQUIRE(pose.status == TrackingStatus::Lost);
    const RigidTransform camera = camera_above(cx, cy, yaw);
    tracker.track(view(world, camera, cx, cy, radius, 3), pose, &stats);
    if (pose.status != TrackingStatus::Lost) {
      // world == camera_above(0, 0, 0)'s camera frame of frame 0.
      const PoseError e = pose_error(pose.world_from_camera, camera, start);
      CHECK(e.translation < 0.01);
      CHECK(e.rotation_deg < 0.01);
    }
    return pose.status;
  };
  TrackingStats stats;
  SUBCASE("a regular grid: every one-step shift fits as well") {
    CHECK(run(grid_layout(0, 1), 45, 7, 3, 0.1, stats) == TrackingStatus::Lost);
    CHECK(stats.path == TrackingPath::Ambiguous);
  }
  SUBCASE("a rectangle of four markers: two poses fit") {
    const std::vector<Vec3> rectangle = {{-30, -20, 0}, {30, -20, 0}, {30, 20, 0}, {-30, 20, 0}};
    CHECK(run(rectangle, 1000, 0, 0, 0.3, stats) == TrackingStatus::Lost);
    CHECK(stats.path == TrackingPath::Ambiguous);
  }
  SUBCASE("a square of four markers: four poses fit") {
    const std::vector<Vec3> square = {{-25, -25, 0}, {25, -25, 0}, {25, 25, 0}, {-25, 25, 0}};
    CHECK(run(square, 1000, 0, 0, 0.3, stats) == TrackingStatus::Lost);
    CHECK(stats.path == TrackingPath::Ambiguous);
  }
  SUBCASE("mirror symmetry about a line of markers: the flip shares the line's matches") {
    // Five collinear markers on y = 0 and mirror pairs on both sides: rotating 180 degrees
    // about the line keeps the five correspondences and swaps each pair.
    std::vector<Vec3> mirrored = {{-40, 0, 0}, {-20, 0, 0}, {0, 0, 0}, {20, 0, 0}, {40, 0, 0}};
    for (const Vec3& p : {Vec3{-30, 25, 0}, Vec3{10, 35, 0}, Vec3{35, 15, 0}}) {
      mirrored.push_back(p);
      mirrored.push_back({p.x, -p.y, 0});
    }
    for (const double yaw : {0.3, 0.3 + scan_eval::kPi}) {
      CAPTURE(yaw);
      CHECK(run(mirrored, 1000, 0, 0, yaw, stats) == TrackingStatus::Lost);
      CHECK(stats.path == TrackingPath::Ambiguous);
    }
  }
  SUBCASE("a jittered grid relocalizes correctly or not at all") {
    for (const double jitter : {0.2, 0.5, 1.0, 2.0, 4.0}) {
      CAPTURE(jitter);
      for (std::uint64_t seed = 1; seed <= 5; ++seed) {
        // The pose check inside run() guards against a wrong pose.
        (void)run(grid_layout(jitter, seed), 45, 7, 3, 0.1, stats);
      }
    }
    // With 4 mm of jitter the layout is distinctive enough to relocalize.
    CHECK(run(grid_layout(4.0, 9), 45, 7, 3, 0.1, stats) == TrackingStatus::Relocalized);
  }
  SUBCASE("an irregular layout relocalizes") {
    fe::scanner::Rng rng(3);
    std::vector<Vec3> scattered;
    while (scattered.size() < 40) {
      const Vec3 p{rng.uniform(-90, 90), rng.uniform(-90, 90), rng.uniform(-5, 5)};
      if (std::all_of(scattered.begin(), scattered.end(),
                      [&](const Vec3& q) { return norm(q - p) >= 20; })) {
        scattered.push_back(p);
      }
    }
    CHECK(run(scattered, 60, 10, -5, 0.4, stats) == TrackingStatus::Relocalized);
  }
}

namespace {

// Each point moved by `mm` in a random direction (seeded).
std::vector<Vec3> shaken_points(std::vector<Vec3> points, double mm, std::uint64_t seed) {
  fe::scanner::Rng rng(seed);
  for (Vec3& p : points) {
    const Vec3 d{rng.normal(), rng.normal(), rng.normal()};
    p = p + (d * (mm / norm(d)));
  }
  return points;
}

// A frame whose markers disagree with the map by `mm` each.
Markers3D shaken(Markers3D frame, double mm, std::uint64_t seed) {
  std::vector<Vec3> centers;
  for (const Marker3D& m : frame.markers) {
    centers.push_back(m.center);
  }
  centers = shaken_points(std::move(centers), mm, seed);
  for (std::size_t i = 0; i < centers.size(); ++i) {
    frame.markers[i].center = centers[i];
  }
  return frame;
}

bool same_map(const std::vector<fe::scanner::MapMarker>& a,
              const std::vector<fe::scanner::MapMarker>& b) {
  return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const auto& x, const auto& y) {
    return norm(x.position - y.position) == 0 && x.weight == y.weight &&
           x.observations == y.observations && x.confirmed == y.confirmed;
  });
}

// 40 markers at least 20 mm apart, within 90 mm of the origin (seeded).
std::vector<Vec3> scattered_layout(std::uint64_t seed) {
  fe::scanner::Rng rng(seed);
  std::vector<Vec3> points;
  while (points.size() < 40) {
    const Vec3 p{rng.uniform(-90, 90), rng.uniform(-90, 90), rng.uniform(-5, 5)};
    if (std::all_of(points.begin(), points.end(),
                    [&](const Vec3& q) { return norm(q - p) >= 20; })) {
      points.push_back(p);
    }
  }
  return points;
}

}  // namespace

// A relocalized pose with a residual over max_residual_mm (the map drifted, the frame agrees
// with it only to 0.2 mm) is kept for the pose only when it is far from every other hypothesis
// and has many inliers; the map and the keyframes stay as they were. Anything else stays lost.
TEST_CASE("relocalization above the residual gate: the pose only, and only when unambiguous") {
  // Bootstrap and confirmation from two full views, a lost frame, then the shaken frame.
  const auto run = [](const TrackingOptions& options, const std::vector<Vec3>& world, double cx,
                      double cy, double radius, double shake, TrackingStats& stats) {
    MarkerTracker tracker(options);
    FramePose pose;
    const RigidTransform start = camera_above(0, 0, 0);
    tracker.track(view(world, start, 0, 0, 1000, 0), pose);
    REQUIRE(pose.status == TrackingStatus::Ok);
    tracker.track(view(world, camera_above(0.5, 0, 0), 0, 0, 1000, 1), pose);
    REQUIRE(pose.status == TrackingStatus::Ok);
    Markers3D two = view(world, start, 0, 0, 1000, 2);
    two.markers.resize(2);
    tracker.track(two, pose);
    REQUIRE(pose.status == TrackingStatus::Lost);
    const std::vector<fe::scanner::MapMarker> map = tracker.markers();
    const std::size_t keyframes = tracker.keyframes().size();
    const RigidTransform camera = camera_above(cx, cy, 0.4);
    tracker.track(shaken(view(world, camera, cx, cy, radius, 3), shake, 11), pose, &stats);
    if (pose.status != TrackingStatus::Lost) {
      const PoseError e = pose_error(pose.world_from_camera, camera, start);
      CHECK(e.translation < 0.2);
      CHECK(e.rotation_deg < 0.1);
    }
    if (stats.path == TrackingPath::RelocalizedPoseOnly) {
      CHECK(pose.status == TrackingStatus::Relocalized);
      CHECK(pose.residual_mm > options.max_residual_mm);
      CHECK_FALSE(pose.keyframe);
      CHECK(same_map(map, tracker.markers()));
      CHECK(tracker.keyframes().size() == keyframes);
      const auto matched = static_cast<std::size_t>(
          std::count_if(pose.marker_ids.begin(), pose.marker_ids.end(),
                        [](std::uint32_t id) { return id != fe::scanner::kNoMarkerId; }));
      CHECK(matched == pose.inliers);
      // The next frame predicts from the pose.
      FramePose next;
      TrackingStats next_stats;
      tracker.track(view(world, camera, cx, cy, radius, 4), next, &next_stats);
      CHECK(next_stats.path == TrackingPath::FastPath);
    }
    return pose.status;
  };
  const std::vector<Vec3> scattered = scattered_layout(3);
  TrackingOptions options;
  options.min_bootstrap_markers = 4;
  TrackingStats stats;
  SUBCASE("within the gate: an ordinary relocalization") {
    CHECK(run(options, scattered, 10, -5, 1000, 0.05, stats) == TrackingStatus::Relocalized);
    CHECK(stats.path == TrackingPath::Relocalized);
  }
  SUBCASE("0.2 mm off the map: relocalized for the pose only") {
    CHECK(run(options, scattered, 10, -5, 1000, 0.2, stats) == TrackingStatus::Relocalized);
    CHECK(stats.path == TrackingPath::RelocalizedPoseOnly);
    CHECK(stats.second_score * 2 <= stats.best_score);
  }
  SUBCASE("a residual over twice max_residual_mm stays lost") {
    options.max_residual_mm = 0.08;
    CHECK(run(options, scattered, 10, -5, 1000, 0.2, stats) == TrackingStatus::Lost);
    CHECK(stats.path == TrackingPath::RelocalizationFailed);
  }
  SUBCASE("fewer than twice min_markers inliers stay lost") {
    options.min_markers = 21;
    options.min_bootstrap_markers = 21;
    CHECK(run(options, scattered, 10, -5, 1000, 0.2, stats) == TrackingStatus::Lost);
    CHECK(stats.path == TrackingPath::RelocalizationFailed);
    CHECK(stats.best_score >= options.min_markers);
  }
  SUBCASE("a jittered regular grid stays ambiguous") {
    CHECK(run(options, grid_layout(0, 1), 7, 3, 45, 0.2, stats) == TrackingStatus::Lost);
    CHECK(stats.path == TrackingPath::Ambiguous);
  }
  SUBCASE("a partial copy elsewhere: unambiguous enough to relocalize, not for the pose only") {
    // 22 of the 40 markers again 250 mm away: the wrong pose explains 55 % of the frame, below
    // ambiguity_ratio (0.6) but above the pose-only ratio (0.5).
    std::vector<Vec3> partial = scattered;
    for (std::size_t i = 0; i < 22; ++i) {
      partial.push_back(scattered[i] + Vec3{250, 0, 0});
    }
    CHECK(run(options, partial, 10, -5, 110, 0.05, stats) == TrackingStatus::Relocalized);
    CHECK(stats.path == TrackingPath::Relocalized);
    CHECK(stats.second_score * 2 > stats.best_score);
    CHECK(run(options, partial, 10, -5, 110, 0.2, stats) == TrackingStatus::Lost);
    CHECK(stats.path == TrackingPath::RelocalizationFailed);
  }
  SUBCASE("a near copy of the layout elsewhere: never the wrong copy") {
    // The same 40 markers again 250 mm away, each moved by 0.25 mm: the frame sees the copy.
    std::vector<Vec3> twice = scattered;
    for (const Vec3& p : shaken_points(scattered, 0.25, 7)) {
      twice.push_back(p + Vec3{250, 0, 0});
    }
    CHECK(run(options, twice, 260, -5, 70, 0.2, stats) == TrackingStatus::Lost);
    CHECK(stats.path == TrackingPath::Ambiguous);
  }
}

TEST_CASE("reset() empties the map and starts a new world epoch") {
  const fe::scanner::Simulator sim = make_sim(1600, 1200, 30, 0);
  MarkerTracker tracker;
  FramePose pose;
  for (std::uint64_t f = 0; f < 10; ++f) {
    tracker.track(scan_eval::synthetic_markers(sim, f, f, 0.005, nullptr), pose);
    REQUIRE(pose.status == TrackingStatus::Ok);
  }
  REQUIRE_FALSE(tracker.markers().empty());
  tracker.reset();
  CHECK(tracker.markers().empty());
  CHECK(tracker.keyframes().empty());
  CHECK(tracker.confirmed_count() == 0);
  CHECK(tracker.world_epoch() == 1);
  TrackingStats stats;
  tracker.track(scan_eval::synthetic_markers(sim, 50, 10, 0.005, nullptr), pose, &stats);
  CHECK(pose.status == TrackingStatus::Ok);
  CHECK(stats.path == TrackingPath::Bootstrap);
  CHECK(pose.world_epoch == 1);
  CHECK(norm(pose.world_from_camera.translation) == 0);
  CHECK(pose.keyframe);
  tracker.track(scan_eval::synthetic_markers(sim, 51, 11, 0.005, nullptr), pose);
  CHECK(pose.status == TrackingStatus::Ok);
  const PoseError e = pose_error(pose.world_from_camera, sim.rig_pose(51), sim.rig_pose(50));
  CHECK(e.translation < 0.05);
}

namespace {

// Pipeline frame: reconstructed markers and the truth pose.
struct PipelineFrame {
  Markers3D markers;
  RigidTransform truth;
};

// Renders frames [0, count) and runs detect_markers and reconstruct_markers on each, on all
// hardware threads.
std::vector<PipelineFrame> pipeline_frames(const fe::scanner::Simulator& sim, std::size_t count) {
  std::vector<PipelineFrame> frames(count);
  const unsigned threads = std::max(1U, std::thread::hardware_concurrency());
  std::vector<std::thread> pool;
  std::vector<fe::Status> errors(threads);
  for (unsigned t = 0; t < threads; ++t) {
    pool.emplace_back([&, t] {
      fe::scanner::StereoFrame image;
      for (std::size_t i = t; i < count; i += threads) {
        fe::Status s = sim.render(i, image);
        fe::scanner::Markers2D m2;
        m2.frame = i;
        m2.width = image.left.width();
        m2.height = image.left.height();
        if (s.ok()) {
          s = fe::scanner::detect_markers(image.left.view(), {}, m2.left);
        }
        if (s.ok()) {
          s = fe::scanner::detect_markers(image.right.view(), {}, m2.right);
        }
        if (s.ok()) {
          s = fe::scanner::reconstruct_markers(sim.calibration(), m2, {}, frames[i].markers);
        }
        frames[i].truth = image.truth.world_from_left;
        if (!s.ok() && errors[t].ok()) {
          errors[t] = s;
        }
      }
    });
  }
  for (std::thread& t : pool) {
    t.join();
  }
  for (const fe::Status& s : errors) {
    REQUIRE_MESSAGE(s.ok(), s.to_string());
  }
  return frames;
}

// The rigid transform that best maps the estimated camera poses onto the truth: Kabsch over
// each frame's camera centre and three points 100 mm along its axes.
RigidTransform align_trajectory(const std::vector<RigidTransform>& estimates,
                                const std::vector<RigidTransform>& truths) {
  std::vector<Vec3> source;
  std::vector<Vec3> target;
  const Vec3 axes[] = {{0, 0, 0}, {100, 0, 0}, {0, 100, 0}, {0, 0, 100}};
  for (std::size_t i = 0; i < estimates.size(); ++i) {
    for (const Vec3& a : axes) {
      source.push_back(estimates[i].apply(a));
      target.push_back(truths[i].apply(a));
    }
  }
  const fe::Result<RigidTransform> t = fe::scanner::kabsch(source, target);
  REQUIRE(t.ok());
  return *t;
}

// Least-squares slope of y over x.
double slope(const std::vector<double>& x, const std::vector<double>& y) {
  double mx = 0;
  double my = 0;
  for (std::size_t i = 0; i < x.size(); ++i) {
    mx += x[i];
    my += y[i];
  }
  mx /= static_cast<double>(x.size());
  my /= static_cast<double>(x.size());
  double sxy = 0;
  double sxx = 0;
  for (std::size_t i = 0; i < x.size(); ++i) {
    sxy += (x[i] - mx) * (y[i] - my);
    sxx += (x[i] - mx) * (x[i] - mx);
  }
  return sxx > 0 ? sxy / sxx : 0;
}

}  // namespace

TEST_CASE("tracking accuracy through the image pipeline" * doctest::test_suite("accuracy")) {
  // 640 x 480 keeps the render short; fps 30 makes 240 frames cover 8 s of the orbit (144
  // degrees of azimuth), so the map keeps growing.
  constexpr std::size_t kFrames = 240;
  const fe::scanner::Simulator sim = make_sim(1600, 1200, 30, 2);
  const std::vector<PipelineFrame> frames = pipeline_frames(sim, kFrames);

  MarkerTracker tracker;
  FramePose pose;
  std::vector<RigidTransform> estimates;
  std::vector<RigidTransform> truths;
  std::vector<double> indices;
  std::size_t lost = 0;
  std::size_t lost_with_markers = 0;
  std::size_t relocalized = 0;
  std::size_t markers_seen = 0;
  scan_eval::Distribution track_ms;
  for (std::size_t i = 0; i < kFrames; ++i) {
    const auto t0 = std::chrono::steady_clock::now();
    TrackingStats stats;
    tracker.track(frames[i].markers, pose, &stats);
    const auto t1 = std::chrono::steady_clock::now();
    track_ms.add(std::chrono::duration<double, std::milli>(t1 - t0).count());
    markers_seen += frames[i].markers.markers.size();
    if (!posed(pose)) {
      std::printf(
          "  lost frame %zu: %zu markers, path %d, fast path failed %d, hypotheses %zu, "
          "best %zu second %zu\n",
          i, frames[i].markers.markers.size(), static_cast<int>(stats.path),
          static_cast<int>(stats.fast_path_failed), stats.hypotheses, stats.best_score,
          stats.second_score);
      ++lost;
      lost_with_markers += frames[i].markers.markers.size() >= 4 ? 1 : 0;
      continue;
    }
    relocalized += pose.status == TrackingStatus::Relocalized ? 1 : 0;
    estimates.push_back(pose.world_from_camera);
    truths.push_back(frames[i].truth);
    indices.push_back(static_cast<double>(i));
  }
  REQUIRE(estimates.size() >= kFrames * 9 / 10);
  const RigidTransform truth_from_world = align_trajectory(estimates, truths);

  scan_eval::Distribution translation;
  scan_eval::Distribution rotation;
  std::vector<double> translation_by_frame;
  scan_eval::Distribution first_half;
  scan_eval::Distribution second_half;
  for (std::size_t k = 0; k < estimates.size(); ++k) {
    const PoseError e = pose_error(estimates[k], truths[k], truth_from_world);
    translation.add(e.translation);
    rotation.add(e.rotation_deg);
    translation_by_frame.push_back(e.translation);
    (indices[k] < static_cast<double>(kFrames) / 2 ? first_half : second_half).add(e.translation);
  }
  // Confirmed map markers against the scene markers (nearest; markers are >= 20 mm apart).
  scan_eval::Distribution map_error;
  for (const fe::scanner::MapMarker& m : tracker.markers()) {
    if (!m.confirmed) {
      continue;
    }
    const Vec3 p = truth_from_world.apply(m.position);
    double best = 1e9;
    for (const fe::scanner::Marker& s : sim.markers()) {
      best = std::min(best, norm(s.center - p));
    }
    map_error.add(best);
  }
  std::printf(
      "tracking (1600x1200, sigma 2, %zu frames, %.1f markers/frame): posed %zu (relocalized %zu), "
      "lost %zu (%zu with >= 4 markers)\n",
      kFrames, static_cast<double>(markers_seen) / kFrames, estimates.size(), relocalized, lost,
      lost_with_markers);
  std::printf(
      "  translation rms %.4f max %.4f mm (first half rms %.4f, second half %.4f, "
      "slope %.2e mm/frame)\n",
      translation.rms(), translation.max(), first_half.rms(), second_half.rms(),
      slope(indices, translation_by_frame));
  std::printf("  rotation rms %.5f max %.5f deg\n", rotation.rms(), rotation.max());
  std::printf("  map: %zu confirmed of %zu, error rms %.4f max %.4f mm; %zu keyframes\n",
              map_error.size(), tracker.markers().size(), map_error.rms(), map_error.max(),
              tracker.keyframes().size());
  std::printf("  track(): median %.4f p95 %.4f max %.4f ms\n", track_ms.median(),
              track_ms.quantile(0.95), track_ms.max());
  CHECK(translation.rms() < 0.05);
  CHECK(rotation.rms() < 0.01);
  CHECK(translation.max() < 0.2);
  CHECK(map_error.size() >= 30);
  CHECK(map_error.rms() < 0.05);
  CHECK(map_error.max() < 0.5);

  // Relocalization after a jump back along the trajectory and after a gap.
  for (const std::size_t target : {std::size_t{60}, std::size_t{200}}) {
    CAPTURE(target);
    Markers3D jump = frames[target].markers;
    jump.frame = kFrames + 100 + target;
    tracker.track(jump, pose);
    REQUIRE(pose.status == TrackingStatus::Relocalized);
    const PoseError e = pose_error(pose.world_from_camera, frames[target].truth, truth_from_world);
    std::printf("  relocalized at frame %zu: translation %.4f mm, rotation %.5f deg\n", target,
                e.translation, e.rotation_deg);
    CHECK(e.translation < 0.05);
    CHECK(e.rotation_deg < 0.01);
  }
}
